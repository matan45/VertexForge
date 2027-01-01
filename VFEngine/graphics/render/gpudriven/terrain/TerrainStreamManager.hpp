#pragma once

#include "TerrainGPUAdapter.hpp"
#include "TerrainStreamPolicy.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainSerializer.hpp"
#include <glm/glm.hpp>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <functional>
#include <future>

namespace terrain
{
    class TerrainTile;
}

namespace render::gpudriven
{
    class TerrainMeshBuffer;

    enum class TerrainTileStreamState : uint8_t
    {
        NotLoaded,
        FallbackOnly,
        Streaming,
        FullyLoaded
    };

    struct TerrainTileStreamInfo
    {
        TerrainTileKey key;
        TerrainTileStreamState state = TerrainTileStreamState::NotLoaded;
        uint8_t currentLoadedLOD = 255;
        uint8_t targetLOD = 3;
        float distanceToCamera = 0.0f;
        float priority = 0.0f;
        uint64_t lastAccessFrame = 0;
        size_t gpuMemoryUsage = 0;

        uint8_t loadedLODMask = 0;

        bool hasLODLoaded(uint8_t lod) const { return (loadedLODMask & (1 << lod)) != 0; }
        void setLODLoaded(uint8_t lod) { loadedLODMask |= (1 << lod); }
        void clearLODLoaded(uint8_t lod) { loadedLODMask &= ~(1 << lod); }
    };

    struct TerrainStreamConfig
    {
        size_t memoryBudgetBytes = 512 * 1024 * 1024;
        size_t maxBytesPerFrame = 4 * 1024 * 1024;
        uint32_t maxUploadsPerFrame = 8;
        uint32_t maxFallbackUploadsPerFrame = 16;
        size_t maxFallbackBytesPerFrame = 2 * 1024 * 1024;
        bool keepFallbackLoaded = true;
        float evictionThreshold = 0.9f;
    };

    struct TerrainStreamingStats
    {
        size_t memoryUsedBytes = 0;
        size_t memoryBudgetBytes = 0;
        uint32_t tilesLoaded = 0;
        uint32_t tilesStreaming = 0;
        uint32_t uploadsThisFrame = 0;
        size_t bytesUploadedThisFrame = 0;
        uint32_t fallbackTiles = 0;
        uint32_t fullDetailTiles = 0;
        uint32_t pendingAsyncLoads = 0;
        size_t pendingMemoryBytes = 0;
    };

    struct StreamPriorityEntry
    {
        TerrainTileKey key;
        uint8_t targetLOD;
        float priority;

        bool operator<(const StreamPriorityEntry& other) const
        {
            return priority < other.priority;
        }
    };

    struct TileLODLoadResult
    {
        TerrainTileKey key;
        std::array<terrain::TileLODData, TERRAIN_LOD_LEVEL_COUNT> lodData;
        terrain::TileWeightMapData weightMap;
        std::vector<uint8_t> holeMask;
        bool hasWeightMap = false;
        bool hasHoleMask = false;
        bool success = false;
    };

    struct TileLoadContext
    {
        TerrainTileKey key;
        std::string filePath;
        terrain::TileIndexEntry indexEntry;
        bool hasMeshletCache = false;
        bool valid = false;
        bool askAgain = false; // see services::TileLoadContextResult
    };

    struct TerrainEditedTileBounds
    {
        glm::vec3 worldMin{0.0f};
        glm::vec3 worldMax{0.0f};
    };

    struct PendingTileLoad
    {
        TerrainTileKey key;
        std::future<TileLODLoadResult> future;
        size_t estimatedMemory = 0;
        // VK-1743: TerrainStreamManager::editSequence when the load was submitted.
        uint64_t submitEditSequence = 0;
    };

    class TerrainStreamManager
    {
    public:
        using TileDataLoader = std::function<bool(terrain::TerrainTile&, uint8_t lodLevel)>;
        using TileRAMEvictor = std::function<void(terrain::TerrainTile&)>;
        using TileLoadContextProvider = std::function<TileLoadContext(const TerrainTileKey&)>;

        struct TileWithDistance
        {
            terrain::TerrainTile* tile;
            float distance;
        };

    private:
        TerrainMeshBuffer& terrainBuffer;
        TerrainGPUAdapter& adapter;

        TerrainStreamConfig config;
        TerrainStreamingStats stats;

        TileDataLoader tileDataLoader;
        TileRAMEvictor tileRAMEvictor;
        TileLoadContextProvider tileLoadContextProvider;
        uint32_t maxFileReadsPerFrame = 4;

        std::vector<PendingTileLoad> pendingLoads;
        std::unordered_set<TerrainTileKey, TerrainTileKeyHash> pendingLoadKeys;
        size_t pendingMemoryReserved = 0;

        // VK-1743: an edit's GPU-dirty flags are cleared once it is uploaded, after which the tile
        // looks unedited. Each upload of an edit stamps the tile with a new sequence number, and a
        // load submitted before that stamp is dropped instead of reverting the edit. Only needed
        // while a load is in flight, so the map is emptied whenever none is.
        uint64_t editSequence = 0;
        std::unordered_map<TerrainTileKey, uint64_t, TerrainTileKeyHash> lastEditSequence;

        // VK-1741: world bounds of the tiles whose RESIDENT geometry this update replaced (an
        // edit's re-upload in updateGPUDirtyLODs). Plain streaming uploads add a LOD but change
        // no shadow already rendered, so they are not listed. Cleared at the start of every update.
        std::vector<TerrainEditedTileBounds> editedTileBounds;

        std::unordered_map<TerrainTileKey, TerrainTileStreamInfo, TerrainTileKeyHash> tileInfos;
        std::priority_queue<StreamPriorityEntry> uploadQueue;
        std::unordered_map<TerrainTileKey, terrain::TerrainTile*, TerrainTileKeyHash> tileMap_;

        uint64_t currentFrame = 0;
        size_t currentMemoryUsage = 0;

        // Early-out state: while the camera is static and the previous pass did
        // no work, update() skips the per-frame scan/sort entirely
        glm::vec3 lastStreamCameraPos{0.0f};
        size_t lastVisibleTileCount = 0;
        bool streamingSettled = false;
        bool loadPutOff = false; // in this pass, a tile could not be loaded yet
        bool uploadPutOff = false; // in this pass, the GPU had no room for a LOD

        static constexpr uint8_t FALLBACK_LOD = TERRAIN_LOD_LEVEL_COUNT - 1;

        static constexpr size_t LOD_MEMORY_ESTIMATE[TERRAIN_LOD_LEVEL_COUNT] = {
            6 * 1024 * 1024,    // LOD0: ~6MB
            1536 * 1024,        // LOD1: ~1.5MB
            400 * 1024,         // LOD2: ~400KB
            100 * 1024,         // LOD3: ~100KB
            25 * 1024,          // LOD4: ~25KB
            10 * 1024           // LOD5: ~10KB
        };

    public:
        TerrainStreamManager(TerrainMeshBuffer& terrainBuf,
                             TerrainGPUAdapter& gpuAdapter);
        ~TerrainStreamManager();

        TerrainStreamManager(const TerrainStreamManager&) = delete;
        TerrainStreamManager& operator=(const TerrainStreamManager&) = delete;

        void update(const std::vector<terrain::TerrainTile*>& visibleTiles,
                    const glm::vec3& cameraPosition);

        void setTileDataLoader(TileDataLoader loader) { tileDataLoader = std::move(loader); }
        void setTileRAMEvictor(TileRAMEvictor evictor) { tileRAMEvictor = std::move(evictor); }
        void setTileLoadContextProvider(TileLoadContextProvider provider) { tileLoadContextProvider = std::move(provider); }

        const TerrainStreamingStats& getStats() const { return stats; }

        // VK-1741: tiles whose on-GPU geometry the last update() replaced after an edit; the
        // renderer re-renders the cached shadow pages they overlap.
        const std::vector<TerrainEditedTileBounds>& getEditedTileBounds() const { return editedTileBounds; }

        void clear();

        void evictTile(int32_t coordX, int32_t coordZ);

    private:
        float calculatePriority(float distance,
                                uint8_t targetLOD,
                                uint8_t currentLOD) const;

        uint8_t selectTargetLOD(float distance) const;

        void processEvictions(const glm::vec3& cameraPosition);

        void evictTileLOD(const TerrainTileKey& key, uint8_t lodLevel);

        size_t estimateLODMemory(const terrain::TerrainTile& tile, uint8_t lodLevel) const;

        // Uploads a LOD that is not on the GPU. Does not try it while there is no room for one of its size.
        bool uploadMissingLOD(const terrain::TerrainTile& tile, uint8_t lodLevel);

        void pollCompletions();
        void submitAsyncLoad(const TerrainTileKey& key, size_t memEstimate);
        bool hasPendingLoad(const TerrainTileKey& key) const;
        void cancelPendingLoadsForTile(const TerrainTileKey& key);

        void buildSortedTileList(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                 const glm::vec3& cameraPosition,
                                 std::vector<TileWithDistance>& outSorted);

        void updateFallbackLODs(const std::vector<TileWithDistance>& sortedTiles);

        void updateGPUDirtyLODs(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                uint32_t& fileReadsThisFrame);

        void updateWeightMapsAndCaves(const std::vector<terrain::TerrainTile*>& visibleTiles);

        void updateDetailLODs();

        void updateStats();

        bool hasDirtyTiles(const std::vector<terrain::TerrainTile*>& visibleTiles) const;

        struct EvictionCandidate
        {
            TerrainTileKey key;
            uint8_t lodLevel;
            float evictionScore;
            size_t memorySize;
        };

        void buildEvictionCandidates(std::vector<EvictionCandidate>& candidates);
    };
}
