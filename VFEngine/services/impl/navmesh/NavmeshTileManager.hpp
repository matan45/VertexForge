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

        NavmeshTileManager(INavmeshProvider* provider, const types::NavmeshBakeSettings& settings,
                          CollectGeometryFunc collectTileGeometry);

        void setOffMeshLinkCollector(CollectOffMeshFunc func) { collectOffMeshLinks = std::move(func); }
        void setAreaModifierCollector(CollectAreaModifiersFunc func) { collectAreaModifiers = std::move(func); }

        bool bakeSingleTile(int tileX, int tileZ);
        bool saveNavmeshTiled(const std::string& directory);
        bool loadNavmeshTiled(const std::string& directory, types::NavmeshBakeSettings& outSettings);

        // Loads every cached tile not currently resident (streaming off / "Load All Tiles")
        int loadAllTilesFromCache();

        // === Whole-world bake support (driven by NavmeshWorldBaker) ===

        // Points the tile cache at a fresh output directory without loading anything
        void prepareTileCache(const std::string& directory);

        // Collects geometry for one tile on the calling thread and submits the bake
        // async (saved to cache on completion). Returns false when the tile has no
        // geometry (skipped — nothing to bake), or when some of its ground cannot be read.
        bool submitWorldBakeTile(const navigation::NavmeshTileCoord& coord);

        // How many tiles the world bake left out because of their ground, since prepareTileCache().
        int getWorldBakeTilesWithoutGround() const { return worldBakeTilesWithoutGround; }

        int getPendingBakeCount() const { return static_cast<int>(pendingTileBakes.size()); }

        // Writes index.vfNavIndex from everything currently in the tile cache
        bool finalizeWorldBakeIndex();

        void markTileDirty(int tileX, int tileZ);
        void processDirtyTiles();
        void processOnDemandGeneration();
        void pollTileBakeCompletions();
        StreamingResult updateStreaming();

        void setInvokerSources(std::vector<StreamingSource> sources);
        void setSaveOnDemandToCache(bool save) { saveOnDemandToCache = save; }
        // In play mode, runtime tile rebuilds (obstacles, on-demand streaming) must stay
        // in-memory only and never write back to the authored .vfNavTile assets (VK-1422).
        void setPlayModeActive(bool active) { playModeActive = active; }
        void ensureTiledNavmeshInitialized();

        navigation::NavmeshTileCoord worldToTileCoord(const glm::vec3& worldPos) const;

        void clear();

        // Accessors for event handler delegation
        NavmeshStreamer& getStreamer() { return streamer; }
        navigation::NavmeshTileCache* getTileCache() const { return tileCache.get(); }
        const std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash>& getDirtyTiles() const { return dirtyTiles; }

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

        NavmeshStreamer streamer;
        std::unique_ptr<navigation::NavmeshTileCache> tileCache;
        glm::vec3 lastCameraPos{0.0f};

        std::vector<StreamingSource> invokerSources;
        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> dirtyTiles;
        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> pendingGenerationTiles;
        bool tiledNavmeshInitialized = false;
        bool saveOnDemandToCache = true;
        bool playModeActive = false; // VK-1422: gate disk writes off during play

        // In-flight bake jobs. The handle is used only for throttling (count) and for
        // draining on clear(); the baked result is delivered out-of-band via completedBakes
        // so completion runs on the main thread without per-future polling.
        struct PendingTileBake
        {
            navigation::NavmeshTileCoord coord;
            threading::JobHandle handle;
        };
        std::vector<PendingTileBake> pendingTileBakes;
        static constexpr int MAX_TILE_BAKES_PER_FRAME = 2;

        // Results pushed by bake worker threads, drained + applied on the main thread in
        // pollTileBakeCompletions(). Replaces the old wait_for(0) polling loop.
        struct CompletedTileBake
        {
            navigation::NavmeshTileCoord coord;
            bool saveToCache = true;
            navigation::NavmeshTileData tileData;
        };
        std::mutex completedBakesMutex;
        std::vector<CompletedTileBake> completedBakes;

        // False when some of its ground cannot be read. The navmesh tile stays as it is then: a new one would have a hole.
        bool collectWholeTile(const navigation::NavmeshTileBounds& bounds,
                              navigation::NavmeshInputGeometry& outGeometry) const;
        // Such a tile is looked at again, but not in every frame: each look collects the geometry of the whole terrain.
        bool isWaitingForGround(const navigation::NavmeshTileCoord& coord);
        void waitForGround(const navigation::NavmeshTileCoord& coord);
        static constexpr std::chrono::seconds GROUND_RETRY_DELAY{2};
        std::unordered_map<navigation::NavmeshTileCoord, std::chrono::steady_clock::time_point,
                           navigation::NavmeshTileCoordHash> groundRetryAt;
        int worldBakeTilesWithoutGround = 0;

        void submitTileBake(const navigation::NavmeshTileCoord& coord,
                            navigation::NavmeshInputGeometry geometry,
                            navigation::NavmeshOffMeshConnections offMeshLinks,
                            std::vector<navigation::NavmeshAreaModifier> areaModifiers,
                            bool saveToCache, threading::JobPriority priority);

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
