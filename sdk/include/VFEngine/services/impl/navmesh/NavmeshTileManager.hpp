#pragma once

#include "NavmeshStreamer.hpp"
#include "../../providers/navmesh/INavmeshProvider.hpp"
#include "../../events/navmesh/NavmeshEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/EventTypes.hpp"
#include "navigation/NavmeshTileCache.hpp"
#include "world/WorldTypes.hpp"
#include <glm/glm.hpp>
#include "threading/JobSystem.hpp"
#include <chrono>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <memory>
#include <functional>
#include <optional>
#include <string>

namespace services
{
    struct StreamingResult
    {
        std::vector<navigation::NavmeshTileCoord> loaded;
        std::vector<navigation::NavmeshTileCoord> unloaded;
    };

    class NavmeshTileManager
    {
    public:
        using CollectGeometryFunc = std::function<void(const navigation::NavmeshTileBounds&,
                                                        const types::NavmeshBakeSettings&,
                                                        navigation::NavmeshInputGeometry&)>;
        using CollectOffMeshFunc = std::function<navigation::NavmeshOffMeshConnections(
                                                        const navigation::NavmeshTileBounds&,
                                                        const types::NavmeshBakeSettings&)>;
        using CollectAreaModifiersFunc = std::function<std::vector<navigation::NavmeshAreaModifier>(
                                                        const navigation::NavmeshTileBounds&)>;
        using AreaLoadedFunc = std::function<bool(const navigation::NavmeshTileBounds&)>;
        using TileCoordSet = std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash>;

        NavmeshTileManager(INavmeshProvider* provider, const types::NavmeshBakeSettings& settings,
                          CollectGeometryFunc collectTileGeometry);
        ~NavmeshTileManager();

        void setOffMeshLinkCollector(CollectOffMeshFunc func) { collectOffMeshLinks = std::move(func); }
        void setAreaModifierCollector(CollectAreaModifiersFunc func) { collectAreaModifiers = std::move(func); }
        // Whether everything that stands on this ground is in memory. A tile of the navmesh in use waits until it is:
        // built without a sector next to it, it would lose that sector's walls. Not set: always.
        void setAreaLoadedCheck(AreaLoadedFunc func) { isAreaLoaded = std::move(func); }

        bool bakeSingleTile(int tileX, int tileZ);
        // Replaces the navmesh of the folder as a whole. In the folder in use the tiles are written already, so only the
        // index is, and a tile without a current file. False: the folder still has a whole navmesh, and the log says why.
        bool saveNavmeshTiled(const std::string& directory);
        bool loadNavmeshTiled(const std::string& directory, types::NavmeshBakeSettings& outSettings);

        // Loads every cached tile not currently resident (streaming off / "Load All Tiles")
        int loadAllTilesFromCache();

        // The navmesh is about to be replaced by one that has no tile files: a scene bake, or a single .vfNavmesh.
        // Lets go of the old one's files and work, and streams nothing until a save or a load brings tile files again.
        void detachFiles();

        // The drop links that a scene bake found for its navmesh. Only a bake looks for them, so a tile that is built
        // again gets them from here: they lead nowhere while an obstacle covers the ledge, and lead down again after it.
        void setGeneratedLinks(std::vector<navigation::NavmeshOffMeshConnection> links) { generatedLinks = std::move(links); }

        // === Whole-world bake support (driven by NavmeshWorldBaker) ===
        // Its tiles go to a set of their own, with settings of their own. The navmesh in use, in memory and on disk,
        // stays as it is.

        // False: the folder cannot take a new navmesh (logged).
        bool beginWorldBake(const types::NavmeshBakeSettings& settings, const std::string& directory);

        // The tiles of the new navmesh that the box touches.
        std::vector<navigation::NavmeshTileCoord> computeWorldBakeTiles(const glm::vec3& boundsMin,
                                                                        const glm::vec3& boundsMax) const;

        // Collects geometry for one tile on the calling thread and submits the bake
        // async. Returns false when the tile has no geometry (skipped — nothing to
        // bake), or when some of its ground cannot be read.
        bool submitWorldBakeTile(const navigation::NavmeshTileCoord& coord);

        int getPendingWorldBakeCount() const;

        // Why the new navmesh would have a hole. Empty: every tile so far was baked and written.
        std::string getWorldBakeProblem() const;

        // Makes the baked tiles the navmesh of the folder. Returns why it did not: empty = done. The navmesh in memory
        // is still the old one, the caller loads the new one.
        std::string commitWorldBake();

        // Ends the bake; without a commit its tiles are deleted. Returns the tiles that changed after they were baked.
        TileCoordSet endWorldBake();

        bool isWorldBakeRunning() const { return worldBake.has_value(); }

        int getPendingBakeCount() const { return static_cast<int>(pendingTileBakes.size()); }

        void markTileDirty(int tileX, int tileZ);
        void markTilesDirty(const TileCoordSet& tiles);
        // Marks every tile that something in this box changes. A tile is built with a border around it, so that
        // includes a tile that the box only comes near to.
        void markAreaDirty(const glm::vec3& boundsMin, const glm::vec3& boundsMax);
        void processDirtyTiles();
        void processOnDemandGeneration();
        void pollTileBakeCompletions();
        StreamingResult updateStreaming();

        void setInvokerSources(std::vector<StreamingSource> sources);
        void setSaveOnDemandToCache(bool save) { saveOnDemandToCache = save; }
        // In play mode, runtime tile rebuilds (obstacles, on-demand streaming) must stay
        // in-memory only and never write back to the authored .vfNavTile assets (VK-1422).
        // When Play ends, the tiles that it built or kept from being written are built again from the restored scene.
        void setPlayModeActive(bool active);
        void ensureTiledNavmeshInitialized();

        navigation::NavmeshTileCoord worldToTileCoord(const glm::vec3& worldPos) const;

        void clear();

        // Accessors for event handler delegation
        NavmeshStreamer& getStreamer() { return streamer; }
        navigation::NavmeshTileCache* getTileCache() const { return tileCache.get(); }
        const TileCoordSet& getDirtyTiles() const { return dirtyTiles; }

        void setLastCameraPos(const glm::vec3& pos) { lastCameraPos = pos; }

        // Sector-navmesh coordination
        void prioritizeTilesForBounds(const world::SectorCoord& sectorCoord,
                                       const glm::vec3& boundsMin, const glm::vec3& boundsMax);
        void releaseTilesForSector(const world::SectorCoord& sectorCoord,
                                    const glm::vec3& boundsMin, const glm::vec3& boundsMax);
        std::vector<navigation::NavmeshTileCoord> computeTilesForBounds(
            const glm::vec3& boundsMin, const glm::vec3& boundsMax) const;

        // Event registration for brush and sector subscriptions
        void registerEvents();
        void unregisterEvents();

    private:
        INavmeshProvider* navmeshProvider;
        const types::NavmeshBakeSettings& bakeSettings;
        CollectGeometryFunc collectTileGeometry;
        CollectOffMeshFunc collectOffMeshLinks;
        CollectAreaModifiersFunc collectAreaModifiers;
        AreaLoadedFunc isAreaLoaded;

        std::vector<navigation::NavmeshOffMeshConnection> generatedLinks;
        // What a tile of the navmesh in use is built with. A world bake finds no drop links and gets none of these.
        navigation::NavmeshOffMeshConnections collectLiveLinks(const navigation::NavmeshTileCoord& coord,
                                                               const navigation::NavmeshTileBounds& bounds) const;

        NavmeshStreamer streamer;
        std::unique_ptr<navigation::NavmeshTileCache> tileCache;
        glm::vec3 lastCameraPos{0.0f};

        std::vector<StreamingSource> invokerSources;
        TileCoordSet dirtyTiles;
        TileCoordSet pendingGenerationTiles;
        bool tiledNavmeshInitialized = false;
        bool allTilesResident = false; // see detachFiles()
        bool saveOnDemandToCache = true;
        bool playModeActive = false; // VK-1422: gate disk writes off during play
        // Built from the scene of Play, and not again since. A navmesh that Stop does not load again, because it has no
        // files, still has them.
        TileCoordSet tilesOfPlay;
        // Edits that were not built when Play started. Play builds them in memory only, and Stop loads the files, which
        // do not have them.
        struct EditsBeforePlay
        {
            std::string directory; // of the navmesh; empty: it has no files
            TileCoordSet tiles;
        };
        EditsBeforePlay editsBeforePlay;

        // In-flight bake jobs. The handle is used only for throttling (count) and for
        // draining on clear(); the baked result is delivered out-of-band via completedBakes
        // so completion runs on the main thread without per-future polling.
        struct PendingTileBake
        {
            navigation::NavmeshTileCoord coord;
            threading::JobHandle handle;
            uint32_t worldBakeId = 0; // 0: a tile of the navmesh in use
        };
        std::vector<PendingTileBake> pendingTileBakes;
        static constexpr int MAX_TILE_BAKES_PER_FRAME = 2;
        bool canSubmitLiveTile() const;
        // Of two jobs for one tile, the older could end last.
        bool isBeingBuilt(const navigation::NavmeshTileCoord& coord) const;

        // Results pushed by bake worker threads, drained + applied on the main thread in
        // pollTileBakeCompletions(). Replaces the old wait_for(0) polling loop.
        struct CompletedTileBake
        {
            navigation::NavmeshTileCoord coord;
            bool saveToCache = true;
            bool isOfPlay = false;
            uint32_t worldBakeId = 0;
            navigation::NavmeshTileData tileData;
            std::vector<navigation::NavmeshTileData> coarseVersions; // none when the tile is not saved
        };
        std::mutex completedBakesMutex;
        std::vector<CompletedTileBake> completedBakes;
        void applyLiveTile(const CompletedTileBake& baked);
        void storeWorldBakeTile(const CompletedTileBake& baked);
        // Forgets the rebuilds of the navmesh in use, waiting ones and finished ones.
        void dropLiveTileWork();

        struct WorldBake
        {
            uint32_t id = 0;
            types::NavmeshBakeSettings settings;
            std::unique_ptr<navigation::NavmeshTileCache> tiles;
            TileCoordSet changedTiles; // edited since they were baked
            int tilesWithoutGround = 0;
            int failedTiles = 0;
        };
        std::optional<WorldBake> worldBake;
        uint32_t lastWorldBakeId = 0;

        // False when some of its ground is not loaded or cannot be read. The navmesh tile stays as it is then: a new one
        // would have a hole.
        bool collectWholeTile(const navigation::NavmeshTileBounds& bounds,
                              navigation::NavmeshInputGeometry& outGeometry) const;
        // Such a tile is looked at again, but not in every frame: each look collects the geometry of the whole terrain.
        // It comes after the tiles that were never looked at, so that many of them do not hold up the others.
        std::optional<navigation::NavmeshTileCoord> nextDirtyTile() const;
        static constexpr std::chrono::seconds GROUND_RETRY_DELAY{2};
        std::unordered_map<navigation::NavmeshTileCoord, std::chrono::steady_clock::time_point,
                           navigation::NavmeshTileCoordHash> groundRetryAt;
        // The same for tiles that streaming asks for.
        std::unordered_map<navigation::NavmeshTileCoord, std::chrono::steady_clock::time_point,
                           navigation::NavmeshTileCoordHash> generationRetryAt;

        // Their last write failed, so the file is older than the tile in memory. They are dirty again, and Save writes them.
        TileCoordSet outdatedFiles;
        static constexpr std::chrono::seconds WRITE_RETRY_DELAY{10};

        void submitTileBake(const navigation::NavmeshTileCoord& coord,
                            navigation::NavmeshInputGeometry geometry,
                            navigation::NavmeshOffMeshConnections offMeshLinks,
                            std::vector<navigation::NavmeshAreaModifier> areaModifiers,
                            const types::NavmeshBakeSettings& settings, uint32_t worldBakeId,
                            bool saveToCache, threading::JobPriority priority);
        // The coarser variants of a tile, when the settings ask for them.
        std::vector<navigation::NavmeshTileData> buildCoarseVersions(
            const navigation::NavmeshTileCoord& coord, const navigation::NavmeshInputGeometry& geometry,
            const types::NavmeshBakeSettings& settings, const navigation::NavmeshOffMeshConnections& offMeshLinks,
            const std::vector<navigation::NavmeshAreaModifier>& areaModifiers) const;
        // For a tile that came from a scene bake, which builds none. False: one was not written.
        bool saveLodVariants(navigation::NavmeshTileCache& cache, const navigation::NavmeshTileCoord& coord);
        // Writes the tiles of the files in use into the new set, but not those that `isInMemory` has. False: one of them
        // cannot be read or written (logged).
        bool copyTilesInUse(navigation::NavmeshTileCache& target,
                            const std::function<bool(const navigation::NavmeshTileCoord&)>& isInMemory) const;

        int initialLoadBurst = 0;
        static constexpr int INITIAL_STREAM_LOAD_BURST = 64;

        ::events::SubscriptionToken brushAppliedToken;
        ::events::SubscriptionToken holeBrushAppliedToken;

        // Sector-navmesh coordination
        struct SectorTileRequest
        {
            world::SectorCoord sectorCoord;
            std::vector<navigation::NavmeshTileCoord> tileCoords;
        };

        std::vector<SectorTileRequest> pendingSectorTileRequests;
        // The loaded sectors that need each tile. By sector, not a count: Play, Stop and closing a world reset sectors
        // without a SectorUnloadedNotification, and the same sector is announced again when it loads the next time.
        std::unordered_map<navigation::NavmeshTileCoord, std::unordered_set<world::SectorCoord, world::SectorCoordHash>,
                           navigation::NavmeshTileCoordHash> tileSectors;

        ::events::SubscriptionToken sectorAboutToLoadToken;
        ::events::SubscriptionToken sectorUnloadedToken;

        void processSectorTileRequests();
        static constexpr int MAX_SECTOR_TILE_LOADS_PER_FRAME = 4;
    };
}
