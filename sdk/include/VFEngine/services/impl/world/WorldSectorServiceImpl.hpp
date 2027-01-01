#pragma once

#include "../../interfaces/world/IWorldSectorService.hpp"
#include "../../events/EventTypes.hpp"
#include "../../events/world/WorldInspectionEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/animation/AnimationSnapshotEvents.hpp"
#include "world/WorldSectorManager.hpp"
#include "world/WorldSectorSerialization.hpp"
#include "world/SectorDataLayerOps.hpp"
#include "world/SectorRepartitionPlanner.hpp"
#include "world/WorldDefinition.hpp"
#include "world/SectorStreamer.hpp"
#include "world/GridActionMerge.hpp"
#include "world/SectorAssignment.hpp" // VK-1599: SectorAssignment, returned by resolveEntityAssignment
#include "world/SectorEntityLoader.hpp"
#include "world/PendingReferenceResolver.hpp"
#include "world/SectorRefFieldRegistry.hpp"
#include "world/HLODStreamer.hpp"
#include "world/HLODProxyManager.hpp"
#include "world/HLODSerialization.hpp"
#include "HLODWorldBaker.hpp"
#include "streaming/AsyncLoadQueue.hpp"
#include "streaming/AsyncResultSlot.hpp"
#include "streaming/BudgetedEvictionPool.hpp"
#include "resource/CancellationToken.hpp"
#include "resource/ResourceLoadTypes.hpp"
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <nlohmann/json.hpp>

namespace scene
{
    class SceneGraphSystem;
}

namespace events
{
    class EventDispatcher;
}

namespace services
{
    class WorldSectorServiceImpl : public IWorldSectorService
    {
    public:
        explicit WorldSectorServiceImpl(std::shared_ptr<scene::SceneGraphSystem> sceneGraph);

        void registerEventHandlers() override;
        void update() override;

        [[nodiscard]] bool isWorldMode() const override { return worldMode; }

        bool createWorld(const std::string& name, const std::string& filePath,
                         const world::SectorConfig& sectorConfig,
                         const world::SectorStreamingConfig& streamingConfig);
        // The changed sector files and the .vfworld, without the scene: see saveWorldAndScene. `sceneSaved`: the scene
        // file was written just before, so it has every entity that no sector file has.
        bool saveWorld(bool sceneSaved = false);
        bool loadWorld(const std::string& filePath);

        void clearWorld();

        bool loadSector(uint8_t gridIndex, const world::SectorCoord& coord);
        bool unloadSector(uint8_t gridIndex, const world::SectorCoord& coord);

        // ---- VK-1599: grid management ----------------------------------------------------

        // Appends a grid and its runtime. Returns the new index, or kMaxGrids if the world is
        // already at the cap. The grid starts empty - entities move into it by having their
        // StreamingPolicyComponent::gridIndex set.
        uint8_t addGrid(const std::string& name, const world::SectorConfig& sectorConfig,
                        const world::SectorStreamingConfig& streamingConfig);

        // Removes a grid, unloading its sectors first. Refuses on the primary grid (it is what
        // terrain, ocean, navmesh and HLOD are bound to) and on a grid that still owns sector
        // files - those must be migrated or deleted deliberately, never dropped as a side effect.
        // The refusal message is returned; empty means it happened.
        std::string removeGrid(uint8_t gridIndex);

        // VK-1946: why this grid cannot get another cell size without a repartition; empty means it can.
        [[nodiscard]] std::string resizeRefusal(uint8_t gridIndex) const;
        // Precondition: resizeRefusal is empty. Its entities join their new sectors in the next drain.
        void resizeGrid(uint8_t gridIndex, const world::SectorConfig& config);

        // ---- VK-1598: re-partition / cell-size migration (WorldSectorRepartitionOps.cpp) ----

        // Dry run: does everything applyRepartition does up to, but not including, writing a byte.
        [[nodiscard]] world::RepartitionSummary previewRepartition(uint8_t gridIndex,
                                                                   const world::SectorConfig& newConfig);

        // Destructive. Save World -> read every .vfsector -> re-bucket -> temp-write -> swap, with
        // the outgoing set kept as sectors.bak/ and <world>.vfworld.bak. Reloads the world.
        // Repartitions exactly one grid; the others' sector files are untouched.
        bool applyRepartition(uint8_t gridIndex, const world::SectorConfig& newConfig,
                              world::RepartitionSummary* outSummary = nullptr);

        // The inverse of the creation wizard. Leaves every entity live in the scene graph and the
        // world closed; the scene is UNSAVED afterwards.
        bool convertWorldToFlat();

        // VK-1599: the primary grid's manager. Kept as the no-argument spelling because every
        // caller of this accessor means "the world's main grid".
        world::WorldSectorManager& getSectorManager() { return primaryRuntime().manager; }
        world::WorldSectorManager& getSectorManager(uint8_t gridIndex) { return gridRuntime(gridIndex).manager; }
        const world::WorldDefinition& getWorldDefinition() const { return worldDefinition; }

    private:
        struct AsyncSectorLoadResult
        {
            std::vector<nlohmann::json> entityData;
            world::SectorDataLayers dataLayers;
            // VK-1591: raw .vfsector bytes when this job was a PREFETCH (read only, no parse).
            // entityData/dataLayers stay empty in that case. The flag lives on the RESULT rather
            // than being inferred from sector state, because the sector may have been promoted
            // Prefetching -> Loading while the read was still in flight.
            std::vector<uint8_t> prefetchBytes;
            bool wasPrefetch = false;
            bool success = false;
            // VK-1592: the ResourceLoadScheduler dropped this request before executeLoad ever
            // ran - cancelled by us, evicted by a full queue, or caught in scheduler shutdown.
            // Distinct from success == false, which means the read/parse genuinely failed: an
            // abandoned load is not an error and the streamer simply re-emits next frame.
            //
            // Defaults to TRUE on purpose. ~AsyncResultSlot resolves a dropped request with a
            // default-constructed result, and that is exactly the "never ran" case; submitSectorLoad
            // clears the flag on anything that actually came back from the work lambda.
            bool abandoned = true;
        };

        // VK-1592: sector reads are LoadRequests on the shared ResourceLoadScheduler rather than
        // bare std::async, so the streamer decides WHAT to load and in what order while the
        // scheduler decides WHEN and how many. AsyncResultSlot bridges the scheduler's "I own the
        // worker" model back to the future AsyncLoadQueue polls.
        //
        // The slot pointer here MUST be weak: the only strong reference lives inside the request's
        // executeLoad lambda, so every way the scheduler can drop a request destroys that lambda
        // and lets ~AsyncResultSlot resolve the future. A shared_ptr here would pin the slot,
        // strand the future and hang drainSectorLoads() forever.
        using SectorLoadSlot = streaming::AsyncResultSlot<AsyncSectorLoadResult>;
        struct PendingSectorRequest
        {
            std::weak_ptr<SectorLoadSlot> slot;
            resource::CancellationToken::Ptr cancellation;
            // VK-1600: replaced VK-1591's `prefetchReservation` byte counter. The prefetch pool
            // now holds the in-flight read as a PINNED entry sized by the .vfsector header, so
            // there is one accounting instead of two that had to stay in step across three
            // separate decrement sites. This flag is all the request still needs: whether
            // releasing it should also drop that pool entry.
            bool holdsPrefetchReservation = false;
        };

        // VK-1599: everything that is per-GRID rather than per-world.
        //
        // The ticket framed this as "N manager/streamer instances"; that understates it. Every
        // container below is keyed on a bare SectorCoord, so with two grids they would collide on
        // exactly the same coords that sectorCoordToId does - a grid-1 sector at (0,0) would find
        // the grid-0 blob, cancel the grid-0 request and resolve the grid-0 future. Bundling them
        // per grid keeps every SectorCoord key correct without inventing a composite key type.
        struct GridRuntime
        {
            world::WorldSectorManager manager;
            world::SectorStreamer streamer;

            streaming::AsyncLoadQueue<world::SectorCoord, AsyncSectorLoadResult,
                                      world::SectorCoordHash> pendingAsyncLoads;
            std::unordered_map<world::SectorCoord, PendingSectorRequest,
                               world::SectorCoordHash> sectorRequests;

            // VK-1591: raw .vfsector bytes for sectors in target state Prefetched. Bytes rather
            // than the parsed DOM: exact-size accounting and ~5-10x smaller than
            // vector<nlohmann::json>, which directly bounds the unbounded-prefetch-memory risk.
            // Lives here rather than on world::WorldSector because it is service-private lifecycle
            // state - a WorldSector is a value type that plugins copy and inspect through sdk/.
            std::unordered_map<world::SectorCoord, std::vector<uint8_t>,
                               world::SectorCoordHash> prefetchedBlobs;
            // Running sum of prefetchedBlobs value sizes - bytes ACTUALLY held, which is what
            // the overlay reports. Distinct from the prefetch pool's residentCost(), which
            // also carries the reservations for reads still in flight.
            uint64_t prefetchedBytes = 0;

            // VK-1845: failed reads in a row. After kMaxSectorLoadAttempts the streamer stops offering the sector:
            // it was read again every frame, with an error line each time. An explicit loadSector and Play entry
            // start over.
            std::unordered_map<world::SectorCoord, uint8_t, world::SectorCoordHash> failedLoads;
            std::unordered_set<world::SectorCoord, world::SectorCoordHash> unreadableSectors;

            // VK-1595: a session-only streaming config for tuning radii and budgets without
            // dirtying the world. NEVER serialized - saveWorld writes the grid's persisted config,
            // which this deliberately shadows rather than replaces. Retained across play/stop so a
            // tuning session survives a play test; cleared when the world closes.
            std::optional<world::SectorStreamingConfig> streamingConfigOverride;
        };

        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;

        // VK-1599: never empty, and held by pointer rather than by value. The editor can add a grid
        // to an open world, and a vector reallocation would move every GridRuntime while sector
        // reads are in flight - the executeLoad lambdas and AsyncResultSlot chain hold references
        // that must stay put. Indirection buys stable addresses for at most world::kMaxGrids grids.
        std::vector<std::unique_ptr<GridRuntime>> grids;

        world::WorldDefinition worldDefinition;
        world::SectorEntityLoader entityLoader;
        world::PendingReferenceResolver referenceResolver;
        world::HLODStreamer hlodStreamer;
        world::HLODProxyManager hlodProxyManager;
        HLODWorldBaker hlodBaker;

        // ---- VK-1600: streaming memory pools ----
        //
        // Deliberately world-level rather than per-GridRuntime. VK-1599 left the prefetch byte
        // cap accounted per grid and noted that a shared pool "would need a global eviction
        // policy to decide which grid gives bytes back, which is VK-1600's story" - this is
        // that pool. Memory is a whole-process resource, so N grids must not hold N x the cap.
        //
        // Sector-keyed pools use world::sectorRegistrationId(grid, coord), which is already the
        // unique uint64 name for a (grid, coord) pair, so one flat pool spans every grid with
        // no composite key type.
        //
        // Safe to own the pool OBJECTS here: utilities/streaming is header-only inside
        // Utilities (a StaticLib), so unlike EventDispatcher/ResourceLoadScheduler there is no
        // instance() that could resolve to a per-binary copy.
        using PrefetchPool = streaming::BudgetedEvictionPool<uint64_t>;
        using HlodProxyPool =
            streaming::BudgetedEvictionPool<world::HLODCellCoord, world::HLODCellCoordHash>;

        PrefetchPool prefetchPool;
        HlodProxyPool hlodProxyPool;
        // Cost 1 per sector: this one is a COUNT budget (maxLoadedSectors), not bytes.
        PrefetchPool loadedSectorPool;

        // Monotonic per-update tick, the pools' lastUsedFrame. The service had no frame counter
        // before VK-1600; this is deliberately its own rather than a renderer frame index, so
        // Tests.exe (which never renders) still advances it.
        uint64_t streamingFrame = 0;

        // Latched by warnIfPrefetchBudgetUndersized so the warning fires once per config change
        // rather than once per frame. Cleared by applyEffectiveStreamingConfig.
        bool prefetchBudgetWarned = false;

        // VK-1600: resolved once per update, then read by BOTH the loaded-sector pin and the
        // edit-mode unload veto further down the same update - which used to resolve it itself.
        std::optional<world::SectorCoord> selectedSectorCoord;
        uint8_t selectedSectorGrid = world::kMaxGrids;

        // Reused across frames so the per-frame pool refresh allocates nothing in the steady
        // state, the same contract overlayCells/overlaySources have. forEach cannot mutate the
        // pool while iterating it, so the keys are collected first and touched afterwards.
        std::vector<uint64_t> poolRefreshKeys;
        std::vector<world::HLODCellCoord> poolHlodRefreshKeys;
        std::vector<uint64_t> prefetchEvictionScratch;
        std::vector<world::HLODCellCoord> hlodEvictionScratch;
        std::vector<uint64_t> loadedEvictionScratch;

        // Atomic because the notification handlers that gate on it (entity-deleted,
        // transform-changed, and the VK-1589 streaming-source commands) are published from the
        // "Scripts" frame task, which runs on an enkiTS worker, while every write happens on
        // the main thread. Every use is a plain load or store, so the implicit conversions
        // keep the call sites unchanged.
        std::atomic<bool> worldMode = false;

        // ---- VK-1846: deferred sector assignment ----
        //
        // A new root entity is queued and assigned by drainPendingSectorAssignments(), never inside
        // the notification that announced it. At that moment a prefab has not reached its drop
        // position, the prefab preview and the UI Layer Builder have not tagged their sandbox root
        // yet, and the sector under it may not be loaded - and assigning into a sector whose file
        // was never read makes the next Save World overwrite that file with only the new entity.
        //
        // Keyed by UUID, not by handle: the Play->Stop restore re-creates every entity.
        struct PendingSectorAssignment
        {
            uint64_t uuid = 0;
            uint8_t lastGrid = world::kMaxGrids; // kMaxGrids until the first drain resolved it
            world::SectorCoord lastCoord;
            uint8_t loadAttempts = 0;
            bool cameWithScene = false; // VK-1950: the file of its sector may have an older copy
        };
        static constexpr uint8_t kMaxSectorLoadAttempts = 3;
        // Notifications may come from a frame-task worker; everything else here is main-thread only.
        std::mutex pendingAssignmentsMutex;
        std::vector<PendingSectorAssignment> pendingAssignments;
        // Assigned since the last Save World. The world's files know nothing about them, so loadWorld
        // queues them again, unless Stop brought their sectors back (editedSectors).
        std::unordered_set<uint64_t> unsavedSectorEntities;
        // VK-1845: what the sector files hold of each entity, children included. Most component edits set no dirty
        // flag, so Save World, Play entry and an edit-mode unload compare the content. An unload by hand compares the
        // sector, so that no entity ends up in no file at all. Edit mode only: Play leaves them alone.
        struct SavedEntity
        {
            uint8_t gridIndex = world::kPrimaryGridIndex;
            world::SectorCoord coord;
            // False: that sector was saved without it, and no other one with it yet.
            bool inFile = true;
            uint64_t root = 0; // the root entity that the file has it in, or itself
            std::optional<world::WorldSectorSerialization::EntityContentHash> content; // root entities only
            // The components in the file that no loaded plugin reads; a save drops them. Root entities only.
            std::vector<std::string> missingPlugins;

            [[nodiscard]] bool isIn(uint8_t grid, const world::SectorCoord& sector) const
            {
                return inFile && gridIndex == grid && coord == sector;
            }
        };
        std::unordered_map<uint64_t, SavedEntity> savedEntities;
        // VK-1953: living entities that the file of a sector may have too, and nobody read that file yet: the scene
        // brought them along, or they outlived a repartition. Edit mode only.
        std::unordered_map<uint64_t, std::pair<uint8_t, world::SectorCoord>> unreadCopies;
        // VK-1950: what the scene file holds of the living entities, children included, because no sector file did when
        // it was written or opened. An unload by hand must not destroy such an entity before a sector file has it.
        std::unordered_set<uint64_t> sceneFileEntities;
        // VK-1950: what the unloads in flight take out of the scene, children included. Empty when none is in flight.
        // Edit mode only.
        std::unordered_set<uint64_t> unloadingSubtrees;
        // VK-1950: what a sector file that is being loaded has more than once. Edit mode only.
        std::unordered_set<uint64_t> repeatedFileEntities;
        // VK-1845: the registration ids of loaded sectors with an entity that could not be read. Saving one would drop
        // that entity from the file. Edit mode only: Play leaves them alone.
        std::unordered_set<uint64_t> incompleteSectors;
        // VK-1845: grids, streaming or HLOD settings changed since the last Save World. Play puts it aside with
        // editedSectors.
        bool worldSettingsEdited = false;
        bool savedWorldSettingsEdited = false;
        // True in Play and in the Runtime: a gameplay spawn belongs to no file. Set and cleared with
        // or without an open world: the Runtime announces Play before its world opens (VK-1865).
        std::atomic<bool> gameplaySession = false;
        // Set on every Stop, consumed by the loadWorld the snapshot restore ends in.
        bool playRestorePending = false;
        bool debugDrawSectors = false;
        std::string currentWorldPath;
        // Closed by command in the scene that is still open, so that world's entities are in it.
        std::string closedWorldPath;

        // VK-1595: in-viewport overlay visibility. Session-only editor state, same shape as
        // debugDrawSectors above - the toggle lives in the World Sectors window while the drawing
        // lives in the viewport, and the service is the only thing both can reach.
        bool streamingOverlayVisible = false;

        // VK-1595: the position the streamer actually used as source 0 on the last live frame.
        // The overlay centres on this rather than re-deriving a camera position, so the panel can
        // never disagree with the rings it is drawing.
        glm::vec3 lastStreamingOrigin{0.0f};

        // ---- VK-1845: streaming tests (main thread only, session only) ----
        // Stands in for the camera as streaming source 0.
        std::optional<glm::vec3> testStreamingCentre;
        // Updates in a row that changed nothing and had nothing in flight. Two, because one update can only start work.
        static constexpr uint32_t kSettledPasses = 2;
        uint32_t quietStreamingPasses = 0;
        // What the last pass wanted but a budget or the editor's selection held back.
        uint32_t heldStreamingActions = 0;

        // VK-1595: reused across frames so the overlay path allocates nothing in the steady state.
        // clear() keeps capacity; the snapshot hands out borrowed pointers into these.
        std::vector<::events::world::StreamingOverlayCell> overlayCells;
        std::vector<::events::world::StreamingOverlaySource> overlaySources;

        // VK-1599: each streamer's raw output, and the merged execution order over all of them.
        // Members rather than locals so the steady state costs no per-frame allocation, matching
        // hlodActions below. perGridActions keeps its per-grid capacity across frames.
        std::vector<std::vector<world::SectorStreamingAction>> perGridActions;
        std::vector<world::GridStreamingAction> streamingActions;

        // VK-1600: this frame's resolved streaming sources. A member rather than a local in
        // update() because the eviction pools rank candidates against it from call sites well
        // outside that scope - the prefetch submit and the async HLOD poll callback. Rebuilt
        // (cleared, not freed) at the top of every streaming frame; empty when the streaming
        // gate is shut, which the pools read as "nothing has any residency value".
        std::vector<world::StreamingSource> frameStreamingSources;
        std::vector<world::HLODStreamingAction> hlodActions;

        // VK-1594: proxies whose fade-out completed this frame, drained right after
        // HLODProxyManager::update. A member rather than a local so the steady state costs no
        // per-frame allocation, matching hlodActions above.
        std::vector<world::HLODCellCoord> expiredHlodCells;

        // VK-1590: targets that were already resident when their referencing entity spawned.
        // Batched here rather than probed per-entity so a frame's whole spawn budget costs one
        // resolver pass, not one per entity. Main-thread only, like the rest of update().
        std::vector<uint64_t> refTargetProbeQueue;

        // Multiple streaming sources (camera + gameplay-registered sources)
        std::unordered_map<uint32_t, world::StreamingSource> streamingSources;
        // sourceId -> owning entity UUID, for auto-unregister on entity deletion
        std::unordered_map<uint32_t, uint64_t> streamingSourceOwners;
        uint32_t nextStreamingSourceId = 1;
        // VK-1589: the three fields above are the only state this class shares across threads.
        // update() is pinned to the main thread, but the "Scripts" frame task is not and has no
        // dependency edge to "WorldSector" (EditorFrameTaskGraph.cpp), so a script calling
        // Streaming::registerWorldSource can rehash streamingSources while update() iterates it.
        // Hold this only around the map accesses - never across streamer.update().
        mutable std::mutex streamingSourcesMutex;

        ::events::SubscriptionToken transformChangedToken;
        ::events::SubscriptionToken editorModeChangedToken;
        ::events::SubscriptionToken cameraPositionToken;
        ::events::SubscriptionToken entityDeletedToken;

        ::events::SubscriptionToken sceneLoadedToken;
        ::events::SubscriptionToken sceneClearedToken;
        ::events::SubscriptionToken entityCreatedToken;
        ::events::SubscriptionToken prefabInstantiatedToken; // VK-1846
        ::events::SubscriptionToken entityReparentedToken;   // VK-1845
        ::events::SubscriptionToken terrainCreatedToken;
        ::events::SubscriptionToken terrainLoadedToken;
        ::events::SubscriptionToken streamingPolicyChangedToken; // VK-1597

        glm::vec3 cachedCameraPos{0.0f};
        std::chrono::steady_clock::time_point lastUpdateTime = std::chrono::steady_clock::now();

        // VK-1593: last frame's position per streaming-source id, purely to derive velocity.
        // Rebuilt into the scratch map each frame and swapped, so a source that unregisters drops
        // out on its own. Main-thread only (update()), unlike streamingSources above - it is
        // never touched from the "Scripts" task, so it needs no lock.
        std::unordered_map<uint32_t, glm::vec3> lastSourcePositionsForVelocity;
        std::unordered_map<uint32_t, glm::vec3> sourceVelocityScratch;

        // Saved state for play/stop transitions
        world::WorldDefinition savedWorldDefinition;
        std::string savedWorldPath;
        // The edited world's sectors at Play entry, one manager per grid. loadWorld puts them back after
        // Stop: the files on disk lack every edit that was not saved before Play.
        std::vector<world::WorldSectorManager> editedSectors;
        // The unloads that Play interrupted. The scene that Stop brings back has these entities again.
        struct InterruptedUnload
        {
            uint8_t gridIndex = 0;
            world::SectorCoord coord;
            std::vector<uint64_t> uuids;
        };
        std::vector<InterruptedUnload> interruptedUnloads;
        std::unordered_set<uint64_t> interruptedSubtrees; // their unloadingSubtrees
        // The edited world's session overrides when Stop cleared the scene, one per grid. loadWorld gives them
        // back with editedSectors.
        std::vector<std::optional<world::SectorStreamingConfig>> stoppedOverrides;
        // VK-1889: the edited world's unsavedSectorEntities during Play. The live set starts empty, so
        // whatever a script's scene load clears is not the user's work.
        std::unordered_set<uint64_t> savedUnsavedSectorEntities;

        struct AsyncHlodLoadResult
        {
            world::HLODFileData data;
            bool success = false;
            bool abandoned = true; // see AsyncSectorLoadResult::abandoned
        };
        using HlodLoadSlot = streaming::AsyncResultSlot<AsyncHlodLoadResult>;
        struct PendingHlodRequest
        {
            std::weak_ptr<HlodLoadSlot> slot;
            resource::CancellationToken::Ptr cancellation;
        };
        streaming::AsyncLoadQueue<world::HLODCellCoord, AsyncHlodLoadResult,
                                  world::HLODCellCoordHash> pendingHlodLoads;
        std::unordered_map<world::HLODCellCoord, PendingHlodRequest,
                           world::HLODCellCoordHash> hlodRequests;
        // VK-1955: bakes that could not be read or drawn. Asked for again at once, their files are read in every frame.
        std::unordered_map<world::HLODCellCoord, std::chrono::steady_clock::time_point,
                           world::HLODCellCoordHash> hlodRetryAt;
        // VK-1955: proxies that have to go, but stay whole until what shows their ground instead is there. A fade that
        // starts at the same time as the read of the next one leaves a hole.
        std::unordered_set<world::HLODCellCoord, world::HLODCellCoordHash> leavingHlodCells;

        // Physics state snapshots for velocity/sleep preservation across sector streaming
        struct PhysicsSnapshot
        {
            glm::vec3 linearVelocity{0.0f};
            glm::vec3 angularVelocity{0.0f};
            bool wasSleeping = false;
        };
        std::unordered_map<uint64_t, PhysicsSnapshot> physicsSnapshots; // keyed by entity UUID

        // Animation state snapshots for state preservation across sector streaming
        std::unordered_map<uint64_t, ::events::animation::snapshot::AnimationSnapshot> animationSnapshots;

        // VFX playback snapshots for state preservation across sector streaming
        struct VFXSnapshot
        {
            float emissionTime = 0.0f;
            float spawnAccumulator = 0.0f;
            bool wasPlaying = true;
            bool wasActive = true;
        };
        std::unordered_map<uint64_t, VFXSnapshot> vfxSnapshots; // keyed by entity UUID

        // Audio playback snapshots for state preservation across sector streaming
        struct AudioSnapshot
        {
            bool wasPlaying = false;
            float playbackPosition = 0.0f;
            float volume = 1.0f;
            float pitch = 1.0f;
            bool loop = false;
            bool is3D = false;
            std::string audioPath;
            std::string busName;
        };
        std::unordered_map<uint64_t, AudioSnapshot> audioSnapshots; // keyed by entity UUID

        // ---- VK-1599 grid runtime access -------------------------------------------------
        //
        // `grids` is never empty once the service is constructed, and every accessor clamps: a
        // gridIndex can reach here from a StreamingPolicyComponent authored against a world with
        // more grids than the one now open, and falling back to the primary grid is the
        // non-destructive reading of that.
        [[nodiscard]] uint8_t gridCount() const { return static_cast<uint8_t>(grids.size()); }
        [[nodiscard]] GridRuntime& gridRuntime(uint8_t gridIndex)
        {
            return *grids[gridIndex < grids.size() ? gridIndex : world::kPrimaryGridIndex];
        }
        [[nodiscard]] const GridRuntime& gridRuntime(uint8_t gridIndex) const
        {
            return *grids[gridIndex < grids.size() ? gridIndex : world::kPrimaryGridIndex];
        }
        [[nodiscard]] GridRuntime& primaryRuntime() { return *grids[world::kPrimaryGridIndex]; }
        [[nodiscard]] const GridRuntime& primaryRuntime() const { return *grids[world::kPrimaryGridIndex]; }

        // Rebuild the runtime list to match worldDefinition.grids, preserving nothing. Every path
        // that opens or closes a world goes through it, so a GridRuntime never outlives the grid
        // definition it was built for. Neither does an HLOD bake (VK-1845).
        void rebuildGridRuntimes();

        // The grid whose manager currently buckets this entity, if any. Used by every path that
        // starts from a UUID rather than from a grid - transform changes, selection, entity
        // deletion. Returns kMaxGrids when no grid knows the entity.
        [[nodiscard]] uint8_t findEntityGrid(uint64_t uuid) const;

        // VK-1599: where an entity BELONGS, as opposed to where it currently sits. Reads the grid
        // off its StreamingPolicyComponent and resolves the coord against that grid's own sector
        // size. The single entry point for the five engine sites that used to call
        // world::resolveEntitySectorAssignment with the one sector config there was.
        [[nodiscard]] world::SectorAssignment resolveEntityAssignment(const scene::Entity& entity) const;

        // The per-grid sector configs, in grid order, for the pure resolver in SectorAssignment.
        // Rebuilt on demand rather than cached: it is at most kMaxGrids small PODs, and a cache
        // would need invalidating from every path that edits a grid's config.
        [[nodiscard]] std::vector<world::SectorConfig> gridSectorConfigs() const;

        void handleSectorLoad(uint8_t gridIndex, const world::SectorCoord& coord);
        void handleSectorUnload(uint8_t gridIndex, const world::SectorCoord& coord);
        // VK-1845: a load that never got its entities. The sector was announced as active, so it is announced as
        // gone again, or terrain, ocean and navmesh would keep its tiles.
        void rewindSectorLoad(uint8_t gridIndex, world::WorldSector& sector);
        void noteFailedSectorLoad(uint8_t gridIndex, const world::SectorCoord& coord);

        // VK-1592 scheduler plumbing. submitSectorLoad tracks the future in the grid's
        // pendingAsyncLoads BEFORE handing the work to the scheduler, and returns false when a load
        // for this coord is already tracked - callers that have already begun activation must
        // rewind.
        [[nodiscard]] bool submitSectorLoad(uint8_t gridIndex,
                                            const world::SectorCoord& coord,
                                            resource::LoadImportance importance,
                                            float hintPriority,
                                            uint64_t estimatedBytes,
                                            bool holdsPrefetchReservation,
                                            std::string debugName,
                                            std::function<AsyncSectorLoadResult()> work);
        void releaseSectorRequest(uint8_t gridIndex, const world::SectorCoord& coord);
        void cancelSectorRequest(uint8_t gridIndex, const world::SectorCoord& coord);
        // Drains EVERY grid - it is only ever called when the whole world is changing underneath.
        void drainSectorLoads();
        [[nodiscard]] glm::vec3 sectorCenterWorld(uint8_t gridIndex, const world::SectorCoord& coord) const;
        [[nodiscard]] resource::LoadHint sectorLoadHint(uint8_t gridIndex,
                                                        const world::SectorCoord& coord,
                                                        resource::LoadImportance importance,
                                                        float hintPriority) const;

        void submitHlodLoad(const world::HLODCellCoord& cell, const std::string& filePath,
                            const glm::vec3& cellCenter);

        // VK-1594: destroys the proxy entities and frees its GPU geometry. Always use this rather
        // than a bare hlodProxyManager.unloadProxy - in-memory HLOD meshes are pinned and are
        // never reclaimed by the renderer's ordinary eviction sweep.
        void releaseHLODProxy(const world::HLODCellCoord& cell);
        void releaseAllHLODProxies();
        void cancelHlodRequest(const world::HLODCellCoord& cell);
        // Whether something that will show this cell's ground is still on its way: a sector, or the proxy of another
        // tier. What failed, has no bake or got no room is not.
        [[nodiscard]] bool isHlodSuccessorPending(const world::HLODCellCoord& cell) const;
        void pollAsyncHlodLoads();
        void drainHlodLoads();

        // VK-1591 prefetch ring. beginSectorActivation publishes the two activation
        // notifications and flips the sector to Loading; the prefetch path deliberately
        // publishes nothing until that point.
        void beginSectorActivation(uint8_t gridIndex, world::WorldSector& sector);
        void handleSectorPrefetch(uint8_t gridIndex, const world::SectorCoord& coord);
        void handleSectorPrefetchDrop(uint8_t gridIndex, const world::SectorCoord& coord);
        void launchParseFromCachedBlob(uint8_t gridIndex, const world::SectorCoord& coord);
        void dropPrefetchedBlob(uint8_t gridIndex, const world::SectorCoord& coord);
        // Clears EVERY grid's blob cache, for the same reason drainSectorLoads drains them all.
        // VK-1600: renamed from clearPrefetchedBlobs and widened to drop the prefetch and
        // loaded-sector pools with it. All six call sites force-reset sector state, so blobs and
        // pool residency go stale together; one function is what stops a future reset path
        // remembering one and forgetting the other.
        void clearStreamingResidency();

        // ---- VK-1600: streaming memory pools ----
        //
        // Re-ranks and re-pins every resident pool entry against THIS frame's sources, then
        // syncs each pool's capacity from config. Must run before the frame's actions are
        // dispatched: admission compares a candidate against residents, and a comparison
        // against last frame's ranking is what would let the pool evict the wrong entry.
        void refreshStreamingPools(const std::vector<world::StreamingSource>& sources);
        // Resolves selectedSectorCoord / selectedSectorGrid for this update. Extracted from the
        // dispatch loop so refreshStreamingPools, which runs earlier, can pin the same sector.
        void resolveEditorHeldSector();
        // Negated distance in sectors from `coord` (or a cell centre) to the nearest source -
        // the pools' "higher = keep" priority. Plain distance on purpose, NOT VK-1593's
        // predicted distance: lookahead exists to reorder LOADS, while memory value is about
        // where content actually is.
        [[nodiscard]] float sectorPoolPriority(uint8_t gridIndex, const world::SectorCoord& coord,
                                               const std::vector<world::StreamingSource>& sources) const;
        [[nodiscard]] float hlodPoolPriority(const world::HLODCellCoord& cell,
                                             const std::vector<world::StreamingSource>& sources) const;
        [[nodiscard]] float poolPriorityAt(const glm::vec3& center, float sectorSize,
                                           const std::vector<world::StreamingSource>& sources) const;
        // VK-1600: extracted from the HLOD load-action branch, which built this inline; the pool
        // ranking needs the same centre and the two must not drift.
        [[nodiscard]] glm::vec3 hlodCellCenterWorld(const world::HLODCellCoord& cell,
                                                    const world::HLODTierConfig& tier) const;
        // True for the sector holding the editor's current selection - panels and gizmos hold
        // live references into it, so the count guardrail must pin it exactly as the edit-mode
        // unload rail already vetoes it.
        [[nodiscard]] bool isEditorHeldSector(uint8_t gridIndex, const world::SectorCoord& coord) const
        {
            return selectedSectorCoord.has_value() && gridIndex == selectedSectorGrid &&
                   coord == *selectedSectorCoord;
        }
        // Sum of the per-grid budgets, except that ANY grid declaring itself unlimited (0)
        // makes the whole pool unlimited - a grid that opted out of a bound cannot be bounded
        // by its neighbours' numbers. Templated only so it can read both the uint64_t byte
        // budgets and the uint32_t sector count through one implementation.
        template <typename T>
        [[nodiscard]] uint64_t aggregateGridBudget(T world::SectorStreamingConfig::* field) const
        {
            uint64_t total = 0;
            for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
            {
                const auto value = static_cast<uint64_t>(getEffectiveStreamingConfig(gridIndex).*field);
                if (value == 0)
                    return 0; // one unlimited grid makes the shared pool unlimited
                total += value;
            }
            return total;
        }
        // False when the loaded-sector count budget refuses this activation. Always true when
        // the budget is unlimited (the default), so the guardrail is a pure pass-through until a
        // world opts in.
        [[nodiscard]] bool admitLoadedSector(uint8_t gridIndex, const world::SectorCoord& coord);
        // VK-1600: removeGrid shifts every higher grid's index down by one. The GridRuntimes
        // travel with their own coord-keyed maps, but the pools bake the grid index into their
        // key, so theirs have to be rewritten to match or they address the wrong sector.
        void rekeySectorPoolsAfterGridRemoval(uint8_t removedGrid);
        void executePrefetchEvictions(const std::vector<uint64_t>& evicted);
        void executeHlodEvictions(const std::vector<world::HLODCellCoord>& evicted);
        void executeLoadedSectorEvictions(const std::vector<uint64_t>& evicted);
        // VK-1600: warn ONCE per config change when the prefetch budget cannot hold the ring it
        // is being asked to cache - the pool degrades to refuse-at-cap, which is correct but
        // silently wastes the whole prefetch feature.
        void warnIfPrefetchBudgetUndersized();
        // VK-1955: the bakes that contain this sector stay until new ones replace them.
        void markHLODStale(const world::SectorCoord& coord);
        [[nodiscard]] bool isInHLODBake(const world::SectorCoord& coord) const;
        // What a bake reads of a sector file, to compare two versions of it. Empty when the file cannot be read.
        [[nodiscard]] static std::optional<std::vector<std::string>> savedHLODSources(const std::string& sectorFile);
        bool generateSectorHLOD(const world::SectorCoord& coord, uint8_t tier);
        void processHLODRegenQueue();

        // VK-1594: look a tier up by its id rather than indexing hlodConfig.tiers positionally -
        // the tier table comes from .vfworld verbatim, so index and tier id need not agree.
        [[nodiscard]] const world::HLODTierConfig* findHLODTier(uint8_t tier) const;

        // VK-1594: the cell's baked .vfHLOD. Prefers the per-cell hlodCells inventory; for tier 0
        // it falls back to WorldSector::hlodFilePath so worlds baked before hlodCells existed
        // still resolve. Empty when the cell has no bake.
        // Always returns an ABSOLUTE path - hlodCells is serialized and therefore project-relative,
        // and every caller opens or deletes the result.
        [[nodiscard]] std::string resolveHLODCellPath(const world::HLODCellCoord& cell,
                                                      const world::HLODTierConfig& tierConfig) const;

        // VK-1594: snapshot the per-tier cell work list and hand it to the async baker. Returns
        // whether a bake was started (false if one is already running or nothing needs baking).
        // `missingOnly` leaves out only the cells with a usable bake.
        bool beginHLODBake(bool missingOnly);

        // False without a bake, and for one that is out of date, of another format version or damaged.
        [[nodiscard]] bool hasUsableHLODBake(const world::HLODCellCoord& cell,
                                             const world::HLODTierConfig& tierConfig) const;

        // VK-1594: bake one cell at any tier, synchronously. An earlier bake stays when this fails.
        bool bakeHLODCell(const world::HLODCellCoord& cell);

        // Main-thread bookkeeping for a finished bake. Split out from bakeHLODCell because the
        // async baker runs the generation on a worker and applies the result back here.
        // `outputPath` is empty when the cell has nothing to draw: then it keeps no bake. False when the old bake could
        // not be deleted: it stays, and is out of date.
        bool recordHLODBake(const world::HLODCellCoord& cell, const std::string& outputPath);
        bool removeHLODBake(const world::HLODCellCoord& cell);

        // The streamer loads the cell's proxy again when a bake exists.
        void dropHLODProxy(const world::HLODCellCoord& cell);

        // Stale cells that wait for their automatic re-bake
        // (drained one per frame in edit mode while HLOD is on and streaming is idle).
        // VK-1594: keyed by cell, not sector, so tier 1/2 re-bakes can be queued too.
        std::deque<world::HLODCellCoord> hlodRegenQueue;
        // The queue has baked cells of a world that was saved, and the .vfworld does not say so yet. It is written once,
        // behind the last cell or when something ends the queue early.
        bool rebakesUnwritten = false;
        void writeRebakes();
        void pollAsyncSectorLoads();
        void finalizeSectorLoad(uint8_t gridIndex, const world::SectorCoord& coord,
                                std::vector<nlohmann::json>& entityData,
                                world::SectorDataLayers& dataLayers);
        void publishDataLayersLoaded(uint8_t gridIndex, const world::WorldSector& sector);
        // These roots of the sector are destroyed, a few in every update().
        void queueEntityUnload(uint8_t gridIndex, const world::SectorCoord& coord, const std::vector<uint64_t>& uuids);
        // What came below this entity after its unload began does not go with it: no file may have it there. It becomes a
        // root of the scene where it stands, and joins its sector once that is loaded. It does not load the sector.
        void releaseArrivals(entt::entity leavingRoot);
        // What the user takes out of a root that unloads does not go any more, wherever it is put next.
        void keepTakenOut(entt::entity moved);
        // Destroys everything that is queued for it now. What waits to be spawned goes on waiting.
        void finishEntityUnloads();
        // The end of every sector load: state Loaded, SectorLoadedNotification.
        void finishSectorLoad(uint8_t gridIndex, world::WorldSector& sector);
        // Makes a sector resident without reading its file: its entities are alive already, and it lists them.
        void activateResidentSector(uint8_t gridIndex, const world::SectorCoord& coord);
        // Whether loadWorld is opening the world that was edited before Play, with every entity of its
        // loaded sectors alive again. False when Stop had to reload the scene from disk.
        [[nodiscard]] bool editedWorldIsBack(const std::string& worldPath) const;
        // Why the world's files must not be written now, or nullptr.
        [[nodiscard]] const char* saveRefusal() const;

        // ---- VK-1950: the scene file and the sector files share the entities (world::sectorFileHolds) ----
        // What SaveWorldCommand does.
        bool saveWorldAndScene();
        // See PrepareSceneFileCommand.
        std::unordered_set<uint64_t> prepareSceneFile();
        // The root entities that a sector file holds as they are now. Also writes the loaded sectors into the scene's
        // tag, for openSavedSectors.
        std::unordered_set<uint64_t> rootsHeldBySectorFiles();
        // The scene names this world from now on.
        components::WorldSectorComponent& tagSceneRoot(const std::string& worldPath);
        // Edit mode: loads the sectors again that were loaded when the scene was saved.
        void openSavedSectors();
        // The scene file that is open in the editor, or empty. A game has none.
        [[nodiscard]] static std::string openScenePath();
        static bool saveSceneFile(const std::string& scenePath);
        // VK-1845: why a new world must not be created at this path, or empty.
        [[nodiscard]] static std::string createWorldRefusal(const std::filesystem::path& worldPath);
        // The name of another .vfworld in this world's folder, or empty. It would share the sector files.
        [[nodiscard]] static std::string otherWorldInFolder(const std::filesystem::path& worldPath);

        // ---- VK-1845: what the files hold (see savedEntities). WorldSectorSavedStateOps.cpp ----
        // Call these in Edit mode only.
        // The sector's file was just read. Its entities are not alive yet, except those that stayed alive.
        void rememberFileEntities(uint8_t gridIndex, const world::SectorCoord& coord,
                                  const std::vector<nlohmann::json>& entityData);
        // A root of the sector's file is about to be created. A child that is alive under another entity by now must not
        // come a second time with its old parent: the living one wins, as for a root (adoptLiveEntity). Nor must a copy that a
        // delete or a save has marked since the file was read. Null: the root itself is such a copy.
        void dropOldCopies(uint8_t gridIndex, const world::SectorCoord& coord, nlohmann::json& rootJson);
        // The root entity as it is now is what the sector's file holds.
        void rememberSavedEntity(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid);
        // The same for a root that was alive before its sector loaded: the file decides, not the entity.
        void rememberFileContent(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid,
                                 const nlohmann::json& fileContent);
        // These sectors were just written: a file holds what its sector lists and nothing else.
        void rememberSavedSectors(const std::vector<std::pair<uint8_t, world::SectorCoord>>& sectors);
        void forgetSavedState();
        void rekeySavedStateAfterGridRemoval(uint8_t removedGrid);
        // Part of the world's sectors as far as saving goes: alive, and its root is an entity that streams.
        [[nodiscard]] bool streamsWithSectors(uint64_t uuid) const;
        void warnAboutMissingPlugins(uint8_t gridIndex, const world::WorldSector& sector) const;
        [[nodiscard]] SectorUnloadCheck sectorUnloadCheck(uint8_t gridIndex, const world::SectorCoord& coord);
        // Why unloading this loaded sector by hand would take a saved entity out of every file, or bring an old copy
        // of one back. Empty = it does not.
        [[nodiscard]] std::string unloadRefusal(uint8_t gridIndex, const world::WorldSector& sector);
        // VK-1953: keeps worldDefinition.staleCopies right after a save. `sceneSaved`: see saveWorld.
        void updateStaleCopies(const std::vector<std::pair<uint8_t, world::SectorCoord>>& writtenSectors,
                               bool sceneSaved);
        // Edit mode: the user deleted this entity while the sector whose file has it was not in memory.
        void noteDeletedCopy(uint64_t uuid, entt::entity entity);
        // The living entities of this file, which was written but not read. See unreadCopies.
        void noteUnreadCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                              const std::vector<nlohmann::json>& entityData);
        // Edit mode: lists what this file has although it was saved in another sector since.
        void noteStaleCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                             const std::vector<nlohmann::json>& entityData);
        // Whether it was not listed yet.
        bool addStaleCopy(const world::StaleEntityCopy& copy);
        [[nodiscard]] bool hasStaleCopy(uint8_t gridIndex, const world::SectorCoord& coord) const;
        [[nodiscard]] std::unordered_set<uint64_t> staleCopiesOf(uint8_t gridIndex, const world::SectorCoord& coord) const;
        // Takes the listed copies out of what was read from the sector's file.
        void dropStaleCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                             std::vector<nlohmann::json>& entityData) const;
        [[nodiscard]] bool isIncomplete(uint8_t gridIndex, const world::SectorCoord& coord) const
        {
            return incompleteSectors.contains(world::sectorRegistrationId(gridIndex, coord));
        }
        // Whether an entity of this resident sector differs from the sector's file.
        [[nodiscard]] bool sectorContentEdited(uint8_t gridIndex, const world::WorldSector& sector) const;
        // Marks every resident sector dirty whose content differs from its file.
        void refreshDirtyFromContent();
        // Edit mode: a sector the streamer wants to unload. Marks it dirty and returns true when it has unsaved edits.
        bool keepEditedSector(uint8_t gridIndex, const world::SectorCoord& coord);
        // Edit mode: a root that got a parent is saved inside that parent, and a child that became a root needs a
        // sector.
        void onEntityReparented(entt::entity entity, entt::entity newParent);
        // The topmost parent below the scene root, or the entity itself.
        [[nodiscard]] entt::entity rootEntityOf(entt::entity entity) const;
        // Below the scene root, and not in a prefab or UI layer that an editor window has open.
        [[nodiscard]] bool isInScene(entt::entity entity) const;
        void onTransformChanged(uint64_t uuid, const glm::vec3& newPosition);

        // VK-1846: see PendingSectorAssignment. Queueing does nothing outside world mode or during
        // gameplay.
        void queueSectorAssignment(uint64_t uuid);
        void queueSectorAssignment(const EntityHandle& entity);
        // VK-1950: what the scene brought along joins its sectors.
        void queueRootEntities();
        // Main thread. Runs every update() and at the top of saveWorld.
        void drainPendingSectorAssignments();
        // VK-1950: takes an entity that is about to join a sector out of the list of the one whose file has it.
        void leaveListedSector(uint64_t uuid);
        // Edit mode. Precondition: canReceiveEntity. Lists the entity in the sector exactly once.
        void assignToResidentSector(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid);
        // VK-1866: a root the loader skipped because it is already alive. The sector's load listed it;
        // this maps it too, by its LIVE position, so its moves are saved and migrate it. VK-1845: one that hangs under
        // another entity by now leaves the list instead.
        void adoptLiveEntity(uint64_t uuid, uint8_t gridIndex, const world::SectorCoord& coord);
        // VK-1866: moves an entity's entry (from and to may be the same sector) and restores both dirty
        // flags, which the manager always sets.
        static void moveSectorEntryKeepingDirty(world::WorldSectorManager& fromManager,
                                                const world::SectorCoord& from,
                                                world::WorldSectorManager& toManager,
                                                const world::SectorCoord& to, uint64_t uuid);
        // Moves the queue into unsavedSectorEntities, so it survives a Play session.
        void stashPendingSectorAssignments();
        void clearPendingSectorAssignments();
        [[nodiscard]] size_t pendingSectorAssignmentCount();
        // Edit mode: takes a deleted root entity out of its sector, so Save World drops it from the
        // .vfsector too.
        void onRootEntityDeleted(uint64_t uuid, entt::entity entity);
        // Whether the sector's live entities are all there is of it. No file means there is nothing to
        // lose; otherwise the file must have been read first (the data-loss rule of
        // world::canMigrateEntity).
        [[nodiscard]] static bool isResident(const world::WorldSector* sector)
        {
            return !sector || sector->filePath.empty() || world::canMigrateEntity(*sector);
        }
        // Whether an entity may join this sector: the next Save World can write it. VK-1845: not one with an entity
        // that could not be read.
        [[nodiscard]] bool canReceiveEntity(uint8_t gridIndex, const world::SectorCoord& coord) const
        {
            return isResident(gridRuntime(gridIndex).manager.getSector(coord)) && !isIncomplete(gridIndex, coord);
        }

        // VK-1597: interactive half of the streaming-policy flip - takes effect immediately so the
        // entity survives its former sector's very next unload, without waiting for a save.
        void onStreamingPolicyChanged(uint64_t uuid, bool spatiallyLoaded);

        // VK-1597: authoritative half. The component can also arrive through routes that publish
        // no EntityStreamingPolicyChangedNotification (a script, undo, an entity edited after its
        // assignment was drained, VK-1846), so the notification path alone would leave such an
        // entity bucketed forever. Run at the top of saveWorld, which is the
        // ticket's own "migrates it out on next Save World".
        void reconcileAlwaysLoadedEntities();

        // Metres per tile of the terrain that is loaded, 0 without one.
        [[nodiscard]] static float activeTerrainTileSize();
        // VK-1946: a primary grid that is not a whole number of terrain tiles wide follows the terrain when it may,
        // and is reported otherwise. Returns whether it was resized; announceResizedGrid must follow then.
        bool alignPrimaryGridToTerrain(float worldTileSize);
        // The terrain, the ocean and the World Sectors window read the grid again.
        void announceResizedGrid();
        // VK-1593: position plus the unit look direction of the play-mode camera. Replaces the
        // position-only getter - every caller wanted the pose. `forward` is left zero when there
        // is no primary camera, which SectorStreamer reads as "omni".
        struct CameraPose
        {
            glm::vec3 position{0.0f};
            glm::vec3 forward{0.0f};
        };
        CameraPose getPrimaryCameraPose() const;
        // Where streaming looks from, source 0: the test centre, else the play camera, else the editor viewport.
        [[nodiscard]] CameraPose streamingOrigin() const;
        // Whether it lies in another sector than at the last pass, on any grid. By sector: a camera that only moves
        // would never let streaming settle.
        [[nodiscard]] bool streamingOriginMoved() const;
        // VK-1593: fills StreamingSource::velocity for every source from its own position delta
        // over deltaTime. Deliberately unguarded - SectorStreamer owns the teleport guard and
        // discards the velocity on any frame it classifies as a jump, so there is exactly one
        // place in the engine that decides jump-vs-motion.
        void updateStreamingSourceVelocities(std::vector<world::StreamingSource>& sources,
                                             float deltaTime);
        void drawDebugSectors() const;

        // VK-1595: the ONLY correct way to read a grid's streaming config at runtime - a session
        // override shadows the grid's persisted one. Every former direct read of
        // worldDefinition.streamingConfig goes through here; the persisted member is now touched
        // only by the persistence path and by SetStreamingConfigCommand.
        //
        // VK-1599: the override is per grid, so tuning the clutter grid's radii cannot disturb the
        // landmark grid's.
        [[nodiscard]] const world::SectorStreamingConfig& getEffectiveStreamingConfig(uint8_t gridIndex) const
        {
            const uint8_t index = worldDefinition.clampGridIndex(gridIndex);
            return world::effectiveStreamingConfig(gridRuntime(index).streamingConfigOverride,
                                                   worldDefinition.grid(index).streamingConfig);
        }

        // Push each grid's effective config into its streamer, and the primary grid's into the HLOD
        // streamer. Call after ANY change to an override or to a persisted config, or a streamer
        // keeps running a stale one.
        void applyEffectiveStreamingConfig();

        // VK-1595: clear the session override and unfreeze. Called from every path that closes a
        // world - a tuning override belongs to the world it was tuned against, and a streamer left
        // paused across a world change reads as "streaming is broken".
        void resetStreamingSessionState();

        // VK-1595: refill the overlay buffers and return borrowed views over them.
        // VK-1599: one grid per call - the buffers are shared and the snapshot is documented
        // single-consumer, so returning every grid at once is exactly the aliasing hazard that
        // contract forbids. The panel switches grids instead.
        // VK-1818: the caller owns the buffers, so a second consumer cannot overwrite the panel's.
        [[nodiscard]] ::events::world::StreamingOverlaySnapshot buildOverlaySnapshot(
            uint8_t gridIndex, int32_t maxRadius, std::vector<::events::world::StreamingOverlayCell>& cells,
            std::vector<::events::world::StreamingOverlaySource>& sources);

        // ---- VK-1845: inspection and streaming tests (WorldSectorInspectionOps.cpp) ----
        void registerInspectionHandlers(::events::EventDispatcher& dispatcher);
        [[nodiscard]] uint32_t worldJoinCount(const std::string& worldPath) const;
        [[nodiscard]] std::string closedWorldWithEntities() const;
        [[nodiscard]] WorldCloseCheck worldCloseCheck();
        [[nodiscard]] WorldFileStatus worldFileStatus(bool compareContent);
        [[nodiscard]] WorldSectorSummary summarizeSector(uint8_t gridIndex, const world::WorldSector& sector) const;
        [[nodiscard]] WorldSectorContents sectorContents(uint8_t gridIndex, const world::SectorCoord& coord) const;
        [[nodiscard]] EntitySectorInfo entitySectorInfo(entt::entity entity);
        [[nodiscard]] WorldStreamingStatus worldStreamingStatus();
        bool setTestStreamingCentre(const std::optional<glm::vec3>& position);
        // Play, or a grid that streams in edit mode.
        [[nodiscard]] bool isStreamingActive() const;
        // Whether a load, a spawn, an unload or an assignment is still going to change something.
        [[nodiscard]] bool hasStreamingWork();
        void restartSettling() { quietStreamingPasses = 0; }

        // Drop every gameplay-registered streaming source and restart id allocation.
        // Takes streamingSourcesMutex - do not call while already holding it.
        void clearStreamingSources();

        // VK-1590: one-time full-registry sweep, for references held by entities that already
        // exist when world mode is entered (the main scene). Those never pass through the
        // sector spawn path, so PostLoad registration alone would miss them. Idempotent.
        void rescanEntityReferences();

        // ---- VK-1598 internals (WorldSectorRepartitionOps.cpp) ----

        // The guards both repartition entry points share, phrased as a refusal message: empty
        // means "go ahead". `newConfig` is null for convert-to-flat, which has no target config.
        [[nodiscard]] std::string repartitionRefusal(uint8_t gridIndex,
                                                     const world::SectorConfig* newConfig) const;

        // Reads every .vfsector named by this grid's sectorFilePaths. Returns false on the first
        // unreadable file - a partial read would silently drop a sector's entities.
        [[nodiscard]] bool readAllSourceSectors(uint8_t gridIndex,
                                                std::vector<world::RepartitionSourceSector>& out) const;

        // Destroys every entity any grid's sector manager knows about. Needed before reloading a
        // repartitioned world: clearWorld leaves streamed entities alive in the scene, and
        // SectorEntityLoader skips any UUID already in the registry - so without this the reloaded
        // sectors come back empty and the entities are orphaned at their old coords.
        void destroyAllSectorEntities();

        // Every file of one grid's sectors: the .vfsector files and their tier-0 bakes.
        void appendSectorFiles(uint8_t gridIndex, std::vector<std::filesystem::path>& files) const;
        // The tier-1+ bakes. They sit next to the .vfworld, not in sectors/.
        void appendHLODCellFiles(std::vector<std::filesystem::path>& files) const;
    };

} // namespace services
