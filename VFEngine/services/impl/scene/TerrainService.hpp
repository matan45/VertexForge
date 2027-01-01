#pragma once
#include "../../interfaces/terrain/ITerrainService.hpp"
#include "../../providers/terrain/ITerrainRenderProvider.hpp"
#include "../../data/EntityHandle.hpp"
#include "../../data/HeightLayerStackView.hpp"
#include "../../data/TerrainAuthoringData.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include "../../events/EventDispatcher.hpp"
#include "terrain/TerrainTypes.hpp"
#include "foliage/FoliageTypes.hpp"
#include "vegetation/VegetationScatterTypes.hpp"
#include "math/Frustum.hpp"
#include "../../providers/terrain/ITerrainBrushComputeProvider.hpp"
#include "../../providers/physics/IPhysicsProvider.hpp"
#include "../foliage/FoliagePhysicsActivator.hpp"
#include "terrain/TerrainSerializer.hpp"
#include "terrain/TerrainWeightMap.hpp"
#include "terrain/SurfaceMaskBrushApplicator.hpp"
#include "terrain/PaintBrushTypes.hpp"
#include "terrain/TerrainFileCache.hpp"
#include "terrain/TerrainWorldStreamer.hpp"
#include "TerrainPlantFiles.hpp"
#include "world/WorldTypes.hpp"
#include "asset/AssetRef.hpp"
#include <glm/glm.hpp>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace scene
{
    class SceneGraphSystem;
}

namespace terrain
{
    class TerrainGrid;
    class TerrainTile;
    class TerrainHeightLayerStore; // VK-1645
    struct BaseHeightBlock;
    struct CaveSDFData;
}

namespace components
{
    struct TerrainColliderDebugData;
    struct TerrainComponent;
}

namespace events::caveBrush
{
    struct CaveTileState;
}

namespace events::terrain
{
    struct StrokeTileState;
    struct RestoreSurfaceMaskRegionCommand;
}

namespace events::terrainEdit
{
    struct DeformTerrainCommand;
    struct PaintTerrainLayerCommand;
    struct SetTerrainHolesCommand;
}

namespace events::terrainAuthoring
{
    struct SculptTerrainStrokeCommand;
    struct PaintTerrainLayerStrokeCommand;
    struct ApplyHeightmapCommand;
}

namespace events::terrainMaterial
{
    struct CreateTerrainMaterialAssetCommand;
    struct EditTerrainMaterialLayerCommand;
}

namespace services
{
    class TerrainService : public ITerrainService
    {
    private:
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;

        std::unordered_map<uint64_t, std::unique_ptr<terrain::TerrainGrid>> terrainGrids;

        std::unique_ptr<::events::SubscriptionToken> entityDeletedSubscription;
        std::unique_ptr<::events::SubscriptionToken> sceneClearedSubscription;
        std::unique_ptr<::events::SubscriptionToken> pathsChangedSubscription;

        float flattenTargetHeight = 0.0f;
        bool flattenTargetCaptured = false;

        glm::vec3 rampStartPos{0.0f};
        bool rampStartCaptured = false;

        ITerrainBrushComputeProvider* brushComputeProvider = nullptr;
        IPhysicsProvider* physicsProvider = nullptr;
        FoliagePhysicsActivator foliagePhysicsActivator; // VK-1584 proximity foliage colliders
        std::atomic<bool> saveInProgress{false};
        bool distanceCullingEnabled_ = false;
        float maxTerrainDistSq_ = 0.0f;

        // VK-1573: per-scene foliage type palette (typeIndex -> mesh/material/cull), read by
        // the graphics collector via ITerrainRenderProvider::getFoliagePalette(). Populated via
        // setFoliagePalette() by authoring (VK-1575 brush / VK-1581 scatter).
        std::vector<foliage::FoliageType> foliagePalette;

        // VK-1585: procedural MESH scatter profile (reuses vegetation::ScatterProfile; its
        // paletteEntryIndex indexes foliagePalette). Persisted in the foliage_scatter.json sidecar.
        vegetation::ScatterProfile foliageScatterProfile;

        std::unordered_map<uint64_t, std::shared_ptr<terrain::TerrainFileCache>> fileCaches;
        std::unordered_map<uint64_t, std::unique_ptr<terrain::TerrainWorldStreamer>> worldStreamers;
        std::unordered_map<uint64_t, TerrainPlantFiles> plantFiles;

        // VK-1648. saveTerrain()/saveTerrainIncremental() run on a JobSystem worker -- TerrainSaveJob
        // submits SaveTerrainCommand there -- but TerrainComponent is main-thread state. terrainRef
        // and savePath both own a std::string, and the main thread reads them while a save is in
        // flight (ScenePersistenceService resolves terrainRef on scene reload and PIE,
        // SceneSerializeLights resolves it during a scene save). Assigning them from the worker is
        // a torn read waiting to happen: a truncated terrainRefPath that fails to load next
        // session, or a dereference of a freed buffer.
        //
        // So the worker reads copies that the prepare made (SaveInput), parks what it learned, and the main
        // thread applies it, drained by
        // FlushTerrainSaveResultsCommand from TerrainSaveJob::poll(). The IO all stays on
        // the worker; the component mutation, the new index of the file cache and the
        // TerrainSavedNotification move.
        struct PendingSaveResult
        {
            uint64_t terrainEntityId = 0;
            std::string path;
            asset::AssetGUID metaGuid;
            bool instancesSaved = true; // false leaves the terrain marked as unsaved, so that the next save tries again
            terrain::TerrainFileIndex written; // for the file cache, which the main thread reads during the save
            TerrainPlantFiles::SaveResult vegetation;
            TerrainPlantFiles::SaveResult foliage;
            bool writesBounds = false; // full save only; the incremental path leaves bounds alone
            int32_t gridMinX = 0;
            int32_t gridMinZ = 0;
            int32_t gridMaxX = 0;
            int32_t gridMaxZ = 0;
            uint32_t activeTileCount = 0;
        };
        std::mutex pendingSaveResultsMutex;
        std::vector<PendingSaveResult> pendingSaveResults;

        // Everything the thread of a save works from, copied on the main thread when the save was prepared. It uses no
        // registry, no dispatcher, no map of this service and no file cache: the main thread may change all of them
        // meanwhile. The grid and the plants are not copied. The save lock keeps edits away from them, and whoever
        // destroys them calls waitForSaveWriter() first.
        struct SaveInput
        {
            uint64_t terrainEntityId = 0;
            const terrain::TerrainGrid* grid = nullptr;
            const TerrainPlantFiles* plants = nullptr;
            terrain::TerrainTileConfig tileConfig;
            terrain::TerrainPhysicsConfig physics;
            terrain::TerrainStreamingConfig streaming;
            std::string materialPath;
            std::optional<std::vector<vegetation::BillboardPaletteEntry>> billboardPalette; // none: nobody owns billboards
            std::vector<foliage::FoliageType> foliagePalette;
            vegetation::ScatterProfile foliageScatterProfile;

            // What an incremental save needs of the file cache. Without it the whole terrain was prepared, and all of it
            // is written.
            struct FileState
            {
                terrain::TerrainFileHeader header;
                uint64_t indexTableOffset = 0;
                std::unordered_map<terrain::TileCoord, terrain::TileIndexEntry, terrain::TileCoordHash> index;
                std::unordered_set<terrain::TileCoord, terrain::TileCoordHash> dirtyCoords;
            };
            std::optional<FileState> fileState;
        };
        std::unordered_map<uint64_t, SaveInput> saveInputs; // by terrain, until the save lock is released
        // From a successful prepare until the thread of the save has finished writing.
        std::atomic<bool> saveWriteOwed{false};
        std::unordered_set<uint64_t> changedDuringSave; // terrains whose running save has an older state

        // VK-1978, TerrainPlaySessionOps.cpp. Only from Play until the edited scene is back, and only when a terrain had
        // unsaved work.
        struct KeptTerrain;
        struct PlaySession;
        std::unique_ptr<PlaySession> playSession;
        // The scene got its foliage palette back that way, so its other terrains must not bring theirs.
        bool foliagePaletteTakenBack = false;
        // Which tiles such a terrain had in memory when Play started, until its world has opened again.
        std::unordered_map<uint64_t, std::unordered_set<terrain::TileCoord, terrain::TileCoordHash>> tilesBeforePlay;

        // VK-1614 world-anchored wetness/snow mask. ONE mask, not one per terrain entity: it is
        // world-anchored by definition, the graphics side has a single binding for it, and scenes
        // with two terrains sharing a world are not a case the renderer models today.
        // The service owns the paintable master copy; graphics keeps its own GPU copy and pulls.
        std::shared_ptr<terrain::TerrainSurfaceMaskData> surfaceMask;
        glm::vec4 surfaceMaskWorldRect{0.0f}; // AUTHORED rect, never derived from live grid bounds
        std::string surfaceMaskPath;
        uint64_t surfaceMaskOwner = 0; // terrain entity id the mask belongs to
        std::atomic<bool> surfaceMaskAssignDirty{false};
        std::atomic<bool> surfaceMaskPixelsDirty{false};

        // Cave brush undo: per-tile SDF + hole-mask captured before the current stroke
        // first modifies that tile; drained into an undo command when the stroke finalizes.
        struct CaveStrokeTileBefore
        {
            std::vector<float> sdf;
            std::vector<uint8_t> holeMask;
        };
        std::unordered_map<terrain::TileCoord, CaveStrokeTileBefore, terrain::TileCoordHash> caveStrokeBefore;
        uint64_t caveStrokeEntityId = 0;

        // VK-1615 sculpt / weight-paint / hole / ramp stroke undo. Same shape as the cave
        // block above, with two differences: a per-kind bitmask (so a sculpt stroke does
        // not claim, and therefore cannot clobber, a tile's holes) and an explicit
        // strokeActive latch. The latch is load-bearing -- syncBrushBoundaryHeights is
        // shared with the spline tool, and without it the spline handlers would accumulate
        // snapshots that the next brush stroke pushes as part of its entry.
        enum class StrokeTool : uint8_t { None, Sculpt, Ramp, Paint, Hole, SurfaceMask };

        struct StrokeTileBefore
        {
            uint8_t kinds = 0;
            std::vector<float> heightData;
            std::vector<float> baseHeights; // VK-1645, under the BaseHeights kind
            terrain::TileWeightMapData weightMap;
            std::vector<uint8_t> holeMask;
        };
        std::unordered_map<terrain::TileCoord, StrokeTileBefore, terrain::TileCoordHash> strokeBefore;
        uint64_t strokeEntityId = 0;
        StrokeTool strokeTool = StrokeTool::None;
        bool strokeActive = false;
        // VK-1653: undo label override for the open stroke ("MCP: Sculpt terrain (flatten)"). Empty
        // means strokeLabelFor(strokeTool). Set by beginStroke when it OPENS a stroke, cleared by
        // discardTerrainStroke, so a human stroke can never inherit an MCP label or vice versa.
        std::string strokeLabel;

        // VK-1616: tiles whose physics collider is owed a rebuild when the stroke closes. The
        // hydraulic brush dabs every held frame over a multi-tile region, and
        // rebuildModifiedColliders copies and decimates every tile's heights on the calling thread
        // (the shape itself builds async since VK-1745; mesh regen, by contrast, is capped at
        // MAX_TILE_REGEN per frame), so paying it per dab is the one hitch a large erosion brush
        // would reliably produce. Deferring it leaves the collider stale for the duration of the
        // drag, which is how every DCC sculpting mode behaves; the visual mesh still updates every
        // frame. Only the hydraulic path uses this -- the other brushes keep their per-dab rebuild.
        std::vector<terrain::TileCoord> strokeColliderPending;
        uint64_t strokeColliderEntityId = 0;

        // VK-1745: the camera position of the last terrain visibility tick (getRawVisibleTiles is
        // the only place one exists). rebuildModifiedColliders submits through the async collider
        // path, which picks the tile's physics LOD from the distance to it.
        glm::vec3 lastColliderCameraPosition{0.0f};

        // VK-1645: hydraulic erosion refuses to run over tiles under a reserved height layer.
        // Latched so a held drag logs once instead of once per frame.
        bool hydraulicCoveredWarned = false;

        // VK-1624 runtime (script-driven) edits. Same shape and the same motivation as the VK-1616
        // block above -- the collider rebuild is synchronous and unbudgeted -- but it defers the two
        // seam helpers as well, because unlike the dirty flags they are NOT idempotent:
        // syncBrushBoundaryHeights averages both sides of a seam and writes both, so running it once
        // per edit walks the seam toward the running mean.
        //
        // Height and hole tiles are tracked apart because they need different seam helpers and
        // different neighbour sets (+X/+Z vs all four). Weight edits appear in neither: weight maps
        // have no seams and are not collider input.
        struct RuntimeEditTiles
        {
            std::vector<terrain::TileCoord> heightTiles;
            std::vector<terrain::TileCoord> holeTiles;
        };
        struct RuntimeEditBatch
        {
            // Keyed per terrain entity so a scene with two terrains cannot silently drop the
            // second one's edits. Batching itself is a script-level notion, hence one `open` flag
            // for the service rather than one per entity.
            std::unordered_map<uint64_t, RuntimeEditTiles> pending;
            bool open = false;      // Script called beginBatch and has not flushed yet
            uint32_t openFrames = 0; // Safety net against a script that never flushes

            [[nodiscard]] bool empty() const { return pending.empty(); }
            void clear()
            {
                pending.clear();
                open = false;
                openFrames = 0;
            }
        };
        RuntimeEditBatch runtimeEdit;

        // VK-1614 surface-mask stroke: the painted channel's plane captured once at stroke
        // start (one byte per texel), cropped to the union of the per-dab dirty rects when
        // the stroke finalizes. The transient plane is ~1 MB at the 1024^2 default; only
        // the cropped rect is retained in the undo entry.
        std::vector<uint8_t> strokeMaskBefore;
        uint32_t strokeMaskWidth = 0;
        uint32_t strokeMaskHeight = 0;
        uint32_t strokeMaskChannel = 0;
        terrain::SurfaceMaskBrushApplicator::DirtyRect strokeMaskDirty{};
        std::vector<terrain::StreamingAction> streamingActions; // persistent scratch buffer
        std::vector<std::pair<uint64_t, terrain::TileCoord>> pendingPhysicsTiles;

        // Sector-driven terrain streaming (world mode)
        bool worldModeActive = false;
        world::SectorConfig cachedSectorConfig;
        world::SectorStreamingConfig cachedStreamingConfig;
        std::unique_ptr<::events::SubscriptionToken> sectorActivatedSub;
        std::unique_ptr<::events::SubscriptionToken> sectorDeactivatedSub;
        std::unique_ptr<::events::SubscriptionToken> worldLoadedSub;
        std::unique_ptr<::events::SubscriptionToken> worldClosedSub;
        // VK-1845: set when a world closes with its scene still open. The next visibility tick gives the terrain its
        // own streaming back, not the notification itself: a repartition closes and reopens the world in one go.
        bool leftWorldMode = false;

        struct PendingTileStreamAction
        {
            uint64_t terrainEntityId;
            terrain::TileCoord coord;
            bool isLoad;
        };
        std::vector<PendingTileStreamAction> pendingSectorTileActions;
        // Unloads of tiles that only memory holds in their present state. A save puts them back into the queue.
        std::vector<PendingTileStreamAction> unloadsAfterSave;

        void onSectorActivated(const world::SectorCoord& coord, const world::SectorConfig& config);
        void onSectorDeactivated(const world::SectorCoord& coord, const world::SectorConfig& config);
        // What an earlier event of this sector queued. Both handlers compare with the tiles that are there now, so a
        // queued unload would still take a tile the sector needs again, and a queued load bring back one it gave up.
        void dropPendingTileActions(const world::SectorCoord& coord, const world::SectorConfig& config);
        void processPendingSectorTileActions();
        void activateTilesForLoadedSectors();
        void restoreFlatTerrainStreaming();
        // The tiles that prepareSave() brought in have no plants and no entity, so no tick may leave them like that.
        void unloadTilesBroughtInForSave();
        [[nodiscard]] bool hasUnsavedTile(uint64_t terrainEntityId, const terrain::TileCoord& coord) const;
        // Whether the terrain's file holds this tile, so that it can come back after an unload.
        [[nodiscard]] bool isTileInFile(uint64_t terrainEntityId, const terrain::TileCoord& coord) const;
        // The streaming settings a save writes: the streamer's, else (World mode has none) those of the open file.
        [[nodiscard]] terrain::TerrainStreamingConfig persistedStreamingConfig(uint64_t terrainEntityId) const;

        // Async terrain creation state
        struct PendingTerrainCreation
        {
            TerrainCreationData config;
            std::future<std::unique_ptr<terrain::TerrainGrid>> future;
            std::atomic<float> progress{0.0f};
        };
        std::shared_ptr<PendingTerrainCreation> pendingCreation;

    public:
        explicit TerrainService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph);
        ~TerrainService() override;

        void registerEventHandlers() override;

        EntityHandle createTerrain(const TerrainCreationData& config) override;
        bool beginCreateTerrainAsync(const TerrainCreationData& config);
        TerrainCreationPollResult pollCreateTerrain();
        bool deleteTerrain(EntityHandle terrainEntity) override;
        std::optional<TerrainData> getTerrainData(EntityHandle entity) const override;
        bool hasTerrainComponent(EntityHandle entity) const override;

        bool hasTerrainTileComponent(EntityHandle entity) const;
        std::optional<TerrainTileData> getTerrainTileData(EntityHandle entity) const;

        // VK-1648. Applies every result a save worker parked to its TerrainComponent and publishes
        // the matching TerrainSavedNotification. MAIN THREAD ONLY — that is the whole point; see
        // PendingSaveResult. Safe to call when nothing is pending (one mutex acquisition).
        void flushSaveResults();

        std::vector<terrain::TerrainTile*> getRawVisibleTiles(
            const math::Frustum& frustum,
            const glm::vec3& cameraPosition);

        std::vector<terrain::TerrainTile*> getAllLoadedTiles();

        std::vector<terrain::TerrainTile*> queryVisibleTiles(
            const math::Frustum& frustum,
            const glm::vec3& cameraPosition);

        bool hasActiveTerrain() const { return !terrainGrids.empty(); }
        std::string getTerrainMaterialPath() const;
        void getTerrainGridWorldBounds(glm::vec2& outMin, glm::vec2& outMax) const;

        // VK-1573: foliage palette accessors (surfaced to graphics via TerrainRenderAdapter).
        // setFoliagePalette is the authoring entry point (VK-1575 brush / VK-1581 scatter).
        const std::vector<foliage::FoliageType>& getFoliagePalette() const { return foliagePalette; }
        void setFoliagePalette(std::vector<foliage::FoliageType> palette)
        {
            foliagePalette = std::move(palette);
            // code-review #5: palette change can invalidate the physics activator's per-type collider
            // AABB cache (mesh/shape swap). The render draw cache is handled collector-side by the
            // palette signature hash (FramePreparationSystem, code-review #4).
            foliagePhysicsActivator.onPaletteChanged();
        }

        // VK-1585: foliage scatter profile accessors (parity with the palette; authored via the
        // foliage brush panel's Scatter Rules, persisted in the foliage_scatter.json sidecar).
        const vegetation::ScatterProfile& getFoliageScatterProfile() const { return foliageScatterProfile; }
        void setFoliageScatterProfile(vegetation::ScatterProfile profile) { foliageScatterProfile = std::move(profile); }

        void setDistanceCullingEnabled(bool enabled) { distanceCullingEnabled_ = enabled; }
        void setMaxDrawDistance(float distance) { maxTerrainDistSq_ = distance * distance; }

        void applyBrush(const glm::vec3& worldPosition, float deltaTime, bool invert, bool isFirstApplication);
        void applyPaintBrush(const glm::vec3& worldPosition, float deltaTime, bool invert, bool isFirstApplication);
        void applyHoleBrush(const glm::vec3& worldPosition, bool erase, bool isFirstApplication);
        void applyCaveBrush(const glm::vec3& worldPosition, float deltaTime, bool invert, bool isFirstApplication);
        void finalizeCaveBrush();

        void setBrushComputeProvider(ITerrainBrushComputeProvider* provider) { brushComputeProvider = provider; }
        void setPhysicsProvider(IPhysicsProvider* provider)
        {
            physicsProvider = provider;
            foliagePhysicsActivator.setPhysicsProvider(provider);
        }

        bool addTerrainCollider(EntityHandle terrainEntity);
        void removeTerrainCollider(EntityHandle terrainEntity);
        bool hasTerrainCollider(EntityHandle terrainEntity) const;

        bool saveWeightMaps(uint64_t terrainEntityId, const std::string& path);
        bool loadWeightMaps(uint64_t terrainEntityId, const std::string& path);

        // VK-1614 surface mask lifecycle. Implemented in TerrainSurfaceMaskOps.cpp.
        // createSurfaceMask snapshots the CURRENT terrain world bounds into the authored rect once;
        // nothing recomputes it afterwards, so grid expansion cannot slide painted content.
        bool createSurfaceMask(uint64_t terrainEntityId, uint32_t resolution);
        bool loadSurfaceMask(uint64_t terrainEntityId, const std::string& path);
        bool saveSurfaceMask(const std::string& path);
        void clearSurfaceMask();

        // VK-1648. True when `terrainEntityId` is the terrain the one live mask belongs to. Every
        // surface-mask command and query is gated on this: the service holds a single mask, so an
        // ungated Clear issued from terrain B's details panel destroys terrain A's painted mask
        // and blanks A's TerrainComponent.surfaceMaskPath along with it.
        [[nodiscard]] bool ownsSurfaceMask(uint64_t terrainEntityId) const;
        [[nodiscard]] const terrain::TerrainSurfaceMaskData* getSurfaceMask() const { return surfaceMask.get(); }
        [[nodiscard]] glm::vec4 getSurfaceMaskWorldRect() const { return surfaceMaskWorldRect; }
        [[nodiscard]] const std::string& getSurfaceMaskPath() const { return surfaceMaskPath; }
        [[nodiscard]] bool consumeSurfaceMaskAssignDirty() { return surfaceMaskAssignDirty.exchange(false); }
        [[nodiscard]] bool consumeSurfaceMaskPixelsDirty() { return surfaceMaskPixelsDirty.exchange(false); }

        bool prepareSave(uint64_t terrainEntityId);
        bool prepareSaveIncremental(uint64_t terrainEntityId);
        // Writes what the last prepare of this terrain has collected. Any thread.
        bool writePreparedSave(uint64_t terrainEntityId, const std::string& path);
        EntityHandle loadTerrain(const std::string& path,
                                 const asset::AssetRef& terrainRef = asset::AssetRef::invalid());

        bool addTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ);
        bool removeTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ);

        bool streamInTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ);
        // Gives a tile from the terrain's file its entity and collider.
        void finishStreamedTile(EntityHandle terrainEntity, terrain::TerrainTile& tile);
        bool streamOutTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ);
        void commitStreamingChanges(EntityHandle terrainEntity);
        void loadAllTiles(EntityHandle terrainEntity);
        bool ensureTileLODData(terrain::TerrainTile& tile, uint8_t lodLevel);
        void releaseTileRAMData(terrain::TerrainTile& tile);
        TileLoadContextResult prepareTileLoadContext(int32_t coordX, int32_t coordZ);

        ::events::terrain::TerrainBakeGeometryResult getTerrainBakeGeometry();
        ::events::terrain::TerrainHeightfieldResult getTerrainHeightfield();
        ::terrain::TerrainHeightAtResult getTerrainHeightAt(float worldX, float worldZ);
        ::terrain::TerrainLayerWeightsAtResult getTerrainLayerWeightsAt(float worldX, float worldZ);
        std::vector<::terrain::TerrainLayerWeightsAtResult> getTerrainLayerWeightsBatch(
            const std::vector<glm::vec2>& positions);

        // VK-1624 runtime script edits. Implemented in TerrainRuntimeEditOps.cpp.
        //
        // These run on the Scripts frame task, which is NOT pinned to the main thread. That is safe
        // only because they mutate resident tiles in place and never touch grid structure: Render is
        // transitively ordered after Scripts, and every insertion / removal / regeneration lives
        // inside getRawVisibleTiles on the Render path. Do not add a streamInTile call here.
        uint32_t deformTerrainRuntime(const ::events::terrainEdit::DeformTerrainCommand& cmd);
        uint32_t paintTerrainLayerRuntime(const ::events::terrainEdit::PaintTerrainLayerCommand& cmd);
        uint32_t setTerrainHolesRuntime(const ::events::terrainEdit::SetTerrainHolesCommand& cmd);
        void beginRuntimeTerrainEditBatch();
        uint32_t flushRuntimeTerrainEdits();
        // Drained once per frame from getRawVisibleTiles: welds seams, submits colliders, notifies.
        void drainRuntimeTerrainEdits(const glm::vec3& cameraPosition);
        void discardRuntimeTerrainEdits();

        // --- VK-1653 authoring (MCP P4). MAIN THREAD ONLY, render thread idle. ---
        //
        // Unlike the VK-1624 runtime edits above these are AUTHORING edits: they stream tiles in,
        // load heights, write the authoritative plane, markDirty for save, weld seams, rebuild
        // colliders and push exactly zero or one VK-1615 stroke undo entry -- all before returning.

        // Strokes, in TerrainAuthoringStrokeOps.cpp.
        TerrainStrokeResult sculptTerrainStroke(
            const ::events::terrainAuthoring::SculptTerrainStrokeCommand& cmd);
        TerrainStrokeResult paintTerrainLayerStroke(
            const ::events::terrainAuthoring::PaintTerrainLayerStrokeCommand& cmd);
        TerrainStrokeResult applyHeightmapToTerrain(
            const ::events::terrainAuthoring::ApplyHeightmapCommand& cmd);

        // Queries, in TerrainAuthoringQueryOps.cpp.
        std::vector<TerrainSummary> listTerrains() const;
        std::vector<TerrainHeightSample> getTerrainHeights(EntityHandle terrainEntity,
                                                           const std::vector<glm::vec2>& positions,
                                                           bool pageIn);
        HeightmapProbeResult probeHeightmap(const std::string& path) const;
        [[nodiscard]] bool isSaveLocked() const { return saveInProgress.load(std::memory_order_acquire); }
        // No edit of the user, an agent or the undo history: a save reads the terrain, or a game runs on it.
        [[nodiscard]] bool isAuthoringLocked() const;
        // The open terrain is the one of a running game, or of a scene that is about to be replaced.
        [[nodiscard]] static bool isSaveRefused();
        [[nodiscard]] bool isCreationPending() const { return pendingCreation != nullptr; }

        // Synchronous multi-terrain save, in TerrainPersistenceOps.cpp.
        std::vector<TerrainSaveOutcome> saveTerrains(const std::vector<TerrainSaveRequest>& requests);

        // .vfTerrainMat authoring, in TerrainMaterialAssetOps.cpp.
        CreateTerrainMaterialAssetResult createTerrainMaterialAsset(
            const ::events::terrainMaterial::CreateTerrainMaterialAssetCommand& cmd);
        TerrainMaterialEditResult editTerrainMaterialLayer(
            const ::events::terrainMaterial::EditTerrainMaterialLayerCommand& cmd);
        std::optional<TerrainMaterialInfo> getTerrainMaterialInfo(const std::string& materialPath) const;

    private:
        void registerTerrainCoreHandlers(::events::EventDispatcher& dispatcher);
        void registerBrushHandlers(::events::EventDispatcher& dispatcher);
        void registerTerrainDataHandlers(::events::EventDispatcher& dispatcher);
        void registerAsyncLoadHandlers(::events::EventDispatcher& dispatcher);
        void registerAuthoringHandlers(::events::EventDispatcher& dispatcher); // VK-1653

        void createTileEntities(EntityHandle parentEntity, terrain::TerrainGrid& grid);

        void onEntityDeleted(EntityHandle entity);
        void onSceneCleared();
        // Drops everything the service holds for this terrain. The caller has waited for the thread of a save.
        void forgetTerrain(uint64_t terrainEntityId);

        void keepUnsavedTerrain();
        std::vector<EntityHandle> takeBackUnsavedTerrain();
        // Before a terrain is dropped: one that is kept over Play leaves the maps with all its parts.
        void parkIfKept(uint64_t terrainEntityId);
        [[nodiscard]] EntityHandle findEntityOf(const KeptTerrain& kept, const std::vector<EntityHandle>& taken) const;
        void returnToScene(KeptTerrain& kept, EntityHandle terrainEntity);
        void undoGameEdits(KeptTerrain& kept, uint64_t terrainEntityId);
        // Before EVERY write of a running game to the heights, weights or holes of a tile (`kinds` as in a stroke). What
        // is not remembered here becomes part of the unsaved work at Stop. Runs on the Scripts task too: no file access.
        void rememberBeforeGame(const terrain::TerrainGrid* grid, const terrain::TerrainTile& tile, uint8_t kinds);
        // When the world is open again: queues the loads and unloads that give the terrain the tiles from before Play.
        void restoreTilesBeforePlay();

        // For every change that only a save can keep. During a save it counts for the next one, because the running save
        // has its copy already.
        void markUnsaved(uint64_t terrainEntityId);
        // For what every terrain saves and no terrain owns: the palettes and the foliage scatter profile.
        void markTerrainsUnsaved();
        // For an edit of heights, weights, holes or caves: an incremental save writes only the tiles that are marked. A
        // seam weld also writes neighbours, so call it for them BEFORE the weld: the data of a tile that was released
        // from memory comes back first, or loading it later would undo the weld. A runtime edit marks nothing.
        void markTilesEdited(uint64_t terrainEntityId, const std::vector<terrain::TileCoord>& coords);

        // The last step of a successful prepare.
        bool storeSaveInput(uint64_t terrainEntityId, bool incremental);
        bool saveTerrain(const SaveInput& input, const std::string& path);
        bool saveTerrainIncremental(const SaveInput& input, const std::string& path);
        void endSaveWrite();
        void releaseSaveLock();
        // Main thread, before a terrain is destroyed: the thread of a save may still be reading its grid. That thread
        // never needs the main thread, so this ends.
        void waitForSaveWriter() const { saveWriteOwed.wait(true, std::memory_order_acquire); }
        void syncWeightMapLayerCount(uint64_t terrainEntityId, const std::string& materialPath);
        // The only writer of TerrainComponent::terrainMaterialRef here: the asset's reference count goes along.
        static void setTerrainMaterial(EntityHandle terrainEntity, const asset::AssetRef& material);
        EntityHandle finishLoadTerrain(terrain::TerrainFileHeader& header,
                                       std::vector<terrain::TileIndexEntry>& index,
                                       const std::string& path,
                                       uint64_t indexTableOffset = 0,
                                       const asset::AssetRef& terrainRef = asset::AssetRef::invalid());
        void loadInitialTiles(terrain::TerrainGrid& grid,
                              const terrain::TerrainFileHeader& header,
                              const std::vector<terrain::TileIndexEntry>& index);
        void initTerrainComponent(components::TerrainComponent& comp,
                                  const terrain::TerrainFileHeader& header,
                                  const std::string& path,
                                  uint32_t activeTileCount,
                                  const asset::AssetRef& terrainRef);
        static void publishTerrainCreated(EntityHandle handle, const components::TerrainComponent& component,
                                          const std::string& materialPath);

        void createTileEntity(EntityHandle parentEntity, terrain::TerrainTile* tile, int32_t tileX, int32_t tileZ);
        TerrainTileColliderInfo buildTileColliderInfo(const terrain::TerrainTile& tile,
                                                       EntityHandle terrainEntity,
                                                       std::vector<float>& physicsHeightsOut) const;

        void rebuildModifiedColliders(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                      const std::vector<terrain::TileCoord>& modifiedTiles);
        void syncHoleBoundaries(terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& modifiedTiles);
        void syncBrushBoundaryHeights(terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& modifiedTiles);

        // --- VK-1645: authoritative base vs derived heights (TerrainBrushOps.cpp) ---

        // The one place that decides which height plane an edit owns. Returns the tile's
        // authoritative base block when a reserved height layer covers it, and the tile's own
        // heightData otherwise -- for an uncovered tile the derived plane IS the authority.
        //
        // Static and store-taking on purpose: it is the routing policy for every sculpt path, and
        // this shape lets a CPU-only test exercise it without constructing a TerrainService.
        static std::vector<float>& authoritativeHeights(terrain::TerrainHeightLayerStore& store,
                                                        terrain::TerrainTile& tile);

        // Marks `coords` and their 4-neighbour ring derived-stale, then recomposes unbudgeted.
        // Call after any edit that wrote an authoritative plane, BEFORE the seam sync, the
        // collider rebuild and the undo "after" capture -- all three read derived output.
        // No-op when nothing is covered, so an unlayered terrain pays one hash lookup per tile.
        uint32_t recomposeAfterAuthoritativeEdit(terrain::TerrainGrid* grid,
                                                 const std::vector<terrain::TileCoord>& coords);

        // True when any of `coords` is covered. Used by the paths that refuse to run on covered
        // tiles rather than produce a wrong answer (hydraulic erosion).
        static bool anyTileCovered(terrain::TerrainGrid* grid,
                                   const std::vector<terrain::TileCoord>& coords);

        // Logs once per save when this save cannot re-persist the layer stack, i.e. whenever
        // editing is locked (VK-1646).
        static void warnUnpersistedHeightLayers(const terrain::TerrainGrid& grid);

        // VK-1646. The store to hand TerrainSerializer, or nullptr when this process is not
        // entitled to speak for what is on disk.
        //
        // The serializer reads a non-null store as authoritative: non-empty means "write the
        // sidecar", EMPTY means "the stack was deliberately cleared, delete the sidecar". A store
        // left empty by a FAILED sidecar load is neither -- its emptiness means "unknown" -- and
        // handing it over would answer a read error by destroying the file that caused it. So a
        // locked store is withheld, which routes the serializer to its leave-it-alone branch.
        [[nodiscard]] static const terrain::TerrainHeightLayerStore*
        persistableHeightLayers(const terrain::TerrainGrid& grid);

        // VK-1646. Resolves the `.vfterrainlayers` sidecar for a terrain being loaded and applies
        // the documented outcome: load the bases and stack when the pair matches, otherwise leave
        // the store empty and lock layer authoring so the flattened terrain still opens.
        //
        // Runs after the header is read and before any tile is, so coverage is settled before
        // anything can sculpt.
        static void loadHeightLayerSidecar(const std::string& path,
                                           const terrain::TerrainFileHeader& header,
                                           terrain::TerrainGrid& grid);

        // Marks every tile one layer covers, plus their rings, derived-stale. Does NOT recompose:
        // callers that are about to mutate the stack must mark first, mutate, then recompose,
        // because once the record is gone there is nothing left to ask which tiles it covered.
        static void invalidateHeightLayerTiles(terrain::TerrainGrid& grid, uint64_t layerId);

        // VK-1647. Marks an explicit coord set plus each coord's ring derived-stale. Used by the
        // in-place edit, which has to invalidate the OLD affected set as well as the new one --
        // tiles the edit narrowed off keep their (sticky) coverage and owe a recompose back to
        // base + the rest of the stack.
        static void invalidateHeightLayerCoords(
            terrain::TerrainGrid& grid,
            const std::unordered_set<terrain::TileCoord, terrain::TileCoordHash>& coords);

        // Marks exactly the tiles a reorder can change: the moved layer's affected set intersected
        // with the union of the affected sets of the layers it crossed, plus their rings.
        //
        // That intersection is exact, not a conservative superset. A tile outside the moved layer's
        // affected set never lists it among its contributors, and the crossed layers keep their
        // relative order; a tile inside it but claimed by none of the crossed layers has the moved
        // layer sliding past layers that do not appear in that tile's contributor list at all.
        // Either way composition is unchanged, so invalidating them would be pure waste on a map
        // where one road crosses another once.
        //
        // `lo`/`hi` are stack indices, inclusive, and must bracket the move.
        static void invalidateHeightLayerReorder(terrain::TerrainGrid& grid, uint64_t movedId,
                                                 size_t lo, size_t hi);

        // Marks the terrain unsaved and publishes "the stack changed", for a list UI that would otherwise
        // have to poll. Every mutating layer handler calls it; it is the only place the notification is built.
        void onHeightLayerStackChanged(uint64_t terrainEntityId);

        // High-water mark of outstanding recompose + mesh work since the last time both reached
        // zero, so GetHeightLayerRecomposeProgressQuery's fraction only ever moves forward. Reset
        // by that same handler; nothing else touches it.
        //
        // VK-1648 moved the arithmetic to services::advanceRecomposeProgress and left the state
        // here — the function is pure so a CPU-only test can drive the transitions.
        services::RecomposeProgressLatch heightLayerRecomposeLatch;

        // VK-1648. True for the duration of one stack mutation (apply, restore, remove, visibility,
        // reorder). Layer ops compose synchronously and unbudgeted, so nothing can interleave from
        // another frame — but onHeightLayerStackChanged dispatches to its subscribers INSIDE
        // the handler, and a subscriber that mutated the stack from that callback would reenter a
        // half-finished operation. The guard turns that into a refusal instead of corruption.
        bool heightLayerOpInFlight = false;
        void applyRamp(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                       const glm::vec3& startPos, const glm::vec3& endPos,
                       const terrain::BrushParams& params);
        // VK-1616. Unlike every other sculpt brush this is not a per-tile dispatch: water has to
        // cross tile seams, so it gathers one rect in global vertex space, simulates it in a single
        // dispatch chain, and scatters the result back to every owning tile slot.
        void applyHydraulicErosion(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                   std::shared_ptr<terrain::TerrainFileCache> fileCache,
                                   const glm::vec3& worldPosition, const terrain::BrushParams& params,
                                   float deltaTime, bool invert);
        void flushPendingStrokeColliders();

        // --- VK-1653: mode-free brush cores (TerrainBrushOps.cpp) ---
        //
        // The editor wrappers applyBrush / applyPaintBrush read the tool-mode state (target entity,
        // brush type and params, flatten capture, stamp, ramp) and then call these; the MCP authoring
        // strokes call them directly with explicit parameters. A core never queries editor state,
        // never touches flattenTarget* / rampStart*, never opens or closes a stroke and never checks
        // isAuthoringLocked() -- every one of those belongs to the caller.
        enum class ColliderTiming : uint8_t
        {
            PerDab,     // rebuild the dab's tiles immediately (the editor brushes)
            AtStrokeEnd // queue them on strokeColliderPending, drained by finalizeTerrainStroke
        };
        enum class ChannelEviction : uint8_t
        {
            Allow,  // the editor brush: a 9th layer evicts the least-used channel of the tile
            Refuse  // skip such a tile and count it in DabOutcome::refusedTiles
        };
        struct DabOutcome
        {
            std::vector<terrain::TileCoord> modifiedTiles; // tiles whose plane this dab wrote
            uint32_t footprintTiles = 0; // tiles the brush footprint touched
            uint32_t missingTiles = 0;   // not in the grid and not file-cached
            uint32_t unloadedTiles = 0;  // resident or cached, but heights / weights failed to load
            uint32_t failedTiles = 0;    // GPU dispatch failed
            uint32_t refusedTiles = 0;   // paint skipped under ChannelEviction::Refuse
        };

        // TerrainBrushOps.cpp:249-369 of the pre-VK-1653 applyBrush, unchanged in behaviour. The
        // flatten target and the stamp size are parameters instead of members/queries.
        DabOutcome applySculptDab(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                  terrain::BrushType brushType, const terrain::BrushParams& brushParams,
                                  const glm::vec3& worldPosition, float deltaTime, bool invert,
                                  float flattenTarget, glm::uvec2 stampSize, ColliderTiming colliders);
        // The weight-map (PaintTarget::Layers) half of the pre-VK-1653 applyPaintBrush.
        DabOutcome applyLayerPaintDab(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                      terrain::PaintBrushType brushType,
                                      const terrain::PaintBrushParams& brushParams,
                                      const glm::vec3& worldPosition, float deltaTime, bool invert,
                                      ChannelEviction eviction);
        // Queues tiles on strokeColliderPending (extracted from applyHydraulicErosion).
        void deferStrokeColliders(EntityHandle targetEntity, const std::vector<terrain::TileCoord>& tiles);

        // VK-1653 (TerrainAuthoringQueryOps.cpp). The grid an authoring command addresses:
        // `requested` when it is a live terrain, the parent terrain when it is a terrain TILE, or --
        // when `requested` is invalid -- the only live terrain. Null with an agent-readable reason
        // otherwise (none, ambiguous, not a terrain, an empty shell).
        terrain::TerrainGrid* resolveAuthoringGrid(EntityHandle requested, EntityHandle& terrainOut,
                                                   std::string& errorOut);

        // VK-1624 helpers, in TerrainRuntimeEditOps.cpp.
        // Resolves the terrain whose grid owns the tile under a world XZ position. Unlike
        // getTerrainHeightAt, which just takes terrainGrids.begin(), this is deterministic with more
        // than one terrain in the scene -- and a runtime edit that picked the wrong grid would
        // silently deform terrain the script never named.
        terrain::TerrainGrid* resolveRuntimeEditGrid(const glm::vec2& worldXZ, uint64_t& entityIdOut);
        static void addUniqueTile(std::vector<terrain::TileCoord>& tiles, const terrain::TileCoord& coord);
        // True when paletteLayer already has a channel on this tile, or a genuinely free one exists.
        // False means WeightBrushApplicator would call assignChannel, which evicts the least-used
        // channel, zeroes it and renormalizes the WHOLE tile -- a mutation far outside the brush
        // footprint that the editor only gets away with because VK-1615 snapshots the map first.
        static bool canPaintWithoutEviction(const terrain::TileWeightMapData& weightMap,
                                            uint8_t paletteLayer);

        void generateDebugWireframes(EntityHandle terrainEntity, terrain::TerrainGrid* grid);
        static bool applyHoleMaskToHeights(const terrain::TerrainTile& tile, std::vector<float>& physicsHeights);
        static bool isVertexAdjacentToHole(const terrain::TerrainTile& tile, uint32_t vx, uint32_t vz);
        static void generateTileColliderWireframe(const terrain::TerrainTile& tile,
                                                  components::TerrainColliderDebugData& out);
        static void appendCaveWireframe(const terrain::TerrainTile& tile,
                                        components::TerrainColliderDebugData& out);
        void appendCaveColliders(EntityHandle terrainEntity,
                                 const std::vector<terrain::TerrainTile*>& allTiles);

        // Vegetation and foliage. An exception counts as failed: the terrain file is written already then, so the rest of
        // the save must still be recorded.
        static bool savePlants(const SaveInput& input, const std::string& path, PendingSaveResult& parked);

        // `tiles` tells what happened to the tile files. False also when a palette was not written.
        static bool saveVegetation(const SaveInput& input, const std::string& terrainPath,
                                   TerrainPlantFiles::SaveResult& tiles);
        bool loadVegetation(uint64_t terrainEntityId, const std::string& terrainPath);

        // VK-1575: per-tile foliage sidecars (tile_x_z.vfFoliage) + foliage_palette.json,
        // saved/loaded next to the vegetation sidecars.
        static bool saveFoliage(const SaveInput& input, const std::string& terrainPath,
                                TerrainPlantFiles::SaveResult& tiles);
        bool loadFoliage(uint64_t terrainEntityId, const std::string& terrainPath);

        // Reads the vegetation or foliage of every loaded tile; returns how many tiles have any.
        uint32_t loadTilePlants(PlantKind kind, uint64_t terrainEntityId);

        // Every edit of a tile's plants asks one of these first. No: a save is reading the plants, or they are not in
        // memory and cannot be read (which is logged).
        bool canEditPlants(PlantKind kind, uint64_t terrainEntityId, terrain::TerrainTile& tile);
        terrain::TerrainTile* findTileForPlantEdit(PlantKind kind, const terrain::TileCoord& coord,
                                                   uint64_t& terrainEntityId);
        // ... and calls this after it: the GPU gets the plants again, and until a save wrote them the tile stays loaded
        // and the terrain counts as unsaved.
        void onPlantsEdited(PlantKind kind, uint64_t terrainEntityId, terrain::TerrainTile& tile);
        // Also the plants of the tiles that are not loaded. They are gone from the files with the next save.
        void clearUnloadedPlants(PlantKind kind);
        // For the commands of undo and redo, which keep their entry when one throws. Whoever sends such a command for an
        // edit of the user asks brushsampling::isTerrainEditRefused() first.
        void throwWhileLocked() const;

        // The tile for an undo or redo, with its data in memory. It is brought in from the file when it was unloaded.
        // Null: it was removed from the terrain. Throws when the file holds it but it cannot be read, so that the undo
        // history keeps the entry: call it for all tiles before changing the first.
        terrain::TerrainTile* tileForRestore(uint64_t terrainEntityId, const terrain::TileCoord& coord);
        // The same for plants, whose undo does not name the terrain.
        terrain::TerrainTile* tileForPlantRestore(const terrain::TileCoord& coord, uint64_t& terrainEntityId);

        void registerVegetationBrushHandlers(::events::EventDispatcher& dispatcher);
        void registerFoliageBrushHandlers(::events::EventDispatcher& dispatcher);

        void registerCaveBrushHandlers(::events::EventDispatcher& dispatcher);
        void syncCaveBoundaries(terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& modifiedTiles);
        void syncCaveNeighborEdge(terrain::CaveSDFData& sdf, terrain::TerrainTile& neighbor, int axis);
        void restoreCaveState(uint64_t entityId, const std::vector<::events::caveBrush::CaveTileState>& tiles);

        // VK-1615 stroke undo. Implemented in TerrainStrokeUndoOps.cpp.
        // VK-1653: `label` overrides strokeLabelFor(tool) for the stroke this call OPENS (ignored when
        // it continues an open stroke).
        void beginStroke(uint64_t entityId, StrokeTool tool, bool isFirstApplication,
                         std::string_view label = {});
        // VK-1645: takes the grid so ONE function decides whether a Heights request snapshots the
        // tile's derived plane or its authoritative base. Every call site still passes
        // StrokeDataKind::Heights; the routing lives here and nowhere else.
        void captureStrokeTileBefore(const terrain::TerrainGrid* grid,
                                     const terrain::TerrainTile& tile, uint8_t kinds);
        void beginSurfaceMaskStroke(uint64_t entityId, uint32_t channel, bool isFirstApplication);
        void accumulateStrokeMaskDirty(const terrain::SurfaceMaskBrushApplicator::DirtyRect& rect);
        // VK-1653: returns the number of tiles in the pushed undo entry; 0 = nothing was pushed.
        size_t finalizeTerrainStroke();
        void discardTerrainStroke();
        void restoreStrokeState(uint64_t entityId,
                                const std::vector<::events::terrain::StrokeTileState>& tiles);
        void restoreSurfaceMaskRegion(const ::events::terrain::RestoreSurfaceMaskRegionCommand& cmd);
        static const char* strokeLabelFor(StrokeTool tool);
        void punchCaveHolesForTile(terrain::TerrainTile& tile);
        void rebuildCaveColliders(EntityHandle entity, terrain::TerrainGrid* grid,
                                  const std::vector<terrain::TileCoord>& caveTiles);
        static CaveTileColliderInfo buildCaveTileColliderInfo(const terrain::TerrainTile& tile,
                                                              std::vector<glm::vec3>& worldPositionsOut);

    };
}
