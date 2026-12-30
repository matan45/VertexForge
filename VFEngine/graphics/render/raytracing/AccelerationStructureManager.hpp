#pragma once

#include "ScratchBufferPool.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include "../../core/DeferredDeletionQueue.hpp"
#include "../../core/GraphicsConstants.hpp"
#include "../gpudriven/GPUDrivenTypes.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <unordered_map>
#include <vector>
#include <string>
#include <array>
#include <mutex>

namespace core
{
    class Device;
}

namespace render::gpudriven
{
    class MergedMeshBuffer;
}

namespace render::raytracing
{
    struct BLASEntry
    {
        vk::AccelerationStructureKHR blas;
        vk::Buffer buffer;
        core::VulkanAllocation allocation;
        vk::DeviceAddress deviceAddress = 0;
        vk::DeviceSize size = 0;
        uint32_t lod0VertexOffset = 0;
        uint32_t lod0IndexOffset = 0;
        uint32_t lod0VertexCount = 0;
        uint32_t lod0IndexCount = 0;
        // Terrain only (VK-1742): the upload revision of the geometry this BLAS was built from.
        uint64_t geometryRevision = 0;
    };

    struct ASMemoryBudget
    {
        vk::DeviceSize blasTotalBytes = 0;
        vk::DeviceSize tlasTotalBytes = 0;
        vk::DeviceSize scratchPeakBytes = 0;
        uint32_t blasCount = 0;
        uint32_t tlasInstanceCount = 0;
    };

    class AccelerationStructureManager
    {
    public:
        explicit AccelerationStructureManager(core::Device& device);
        ~AccelerationStructureManager();

        AccelerationStructureManager(const AccelerationStructureManager&) = delete;
        AccelerationStructureManager& operator=(const AccelerationStructureManager&) = delete;

        void init();
        void cleanup();
        void setDeletionQueue(core::DeferredDeletionQueue* queue) { deletionQueue = queue; }

        void notifyMeshReady(const std::string& meshPath,
                             const std::string& submeshName,
                             uint32_t submeshIndex,
                             const gpudriven::SubmeshLocation& submeshLoc);

        void notifyMeshRemoved(const std::string& meshPath,
                               const std::string& submeshName,
                               uint32_t submeshIndex);

        void buildPendingBLAS(vk::CommandBuffer cmd,
                              vk::Buffer vertexBuffer, uint32_t vertexStride,
                              vk::Buffer indexBuffer);

        // Terrain BLAS support. geometryRevision = TerrainLODAllocation::uploadRevision of the LOD
        // named by the offsets (VK-1742): a new revision rebuilds even at unchanged offsets.
        void notifyTerrainTileReady(const std::string& tileKey,
                                    uint32_t vertexOffset, uint32_t vertexCount,
                                    uint32_t indexOffset, uint32_t indexCount,
                                    uint64_t geometryRevision);
        void notifyTerrainTileRemoved(const std::string& tileKey);
        void buildPendingTerrainBLAS(vk::CommandBuffer cmd,
                                     vk::Buffer terrainVertexBuffer, uint32_t vertexStride,
                                     vk::Buffer terrainIndexBuffer);
        bool hasPendingTerrainBLASBuilds() const { std::lock_guard<std::mutex> lock(pendingMutex); return !pendingTerrainBLASBuilds.empty(); }

        // Call it also when nothing is left: it then replaces a TLAS that names instances by an empty one (VK-1929).
        // frameSlot: the frame in flight whose fence the caller has waited for. Its staging buffer is rewritten.
        void buildTLASWithTerrain(vk::CommandBuffer cmd, uint32_t frameSlot,
                                  const std::vector<gpudriven::GPUObjectData>& objects,
                                  uint32_t objectCount,
                                  const gpudriven::MergedMeshBuffer& mergedBuffer,
                                  const std::vector<gpudriven::TerrainTileGPUData>& terrainTiles,
                                  uint32_t terrainTileCount);

        // Drains queued BLAS compactions: reads compacted sizes, copies eligible BLAS into
        // smaller structures, and frees the originals. Must run after buildPending*BLAS and
        // before the TLAS build of the same dispatch (compacted addresses + the rebuild flag
        // are consumed by that build). No-op when nothing is pending.
        void processPendingCompactions(vk::CommandBuffer cmd);

        bool isInitialized() const { return initialized; }
        bool isTLASReady() const { return tlasBuilt; }
        bool tracesInstances() const { return tlasBuilt && currentInstanceCount > 0; }
        bool hasPendingBLASBuilds() const { std::lock_guard<std::mutex> lock(pendingMutex); return !pendingBLASBuilds.empty(); }

        vk::DescriptorSetLayout getTLASDescriptorLayout() const { return tlasDescriptorLayout; }
        // Another set after every rebuild: fetch it for each dispatch, never keep it.
        vk::DescriptorSet getTLASDescriptorSet() const { return tlasDescriptorSet; }

        const ASMemoryBudget& getMemoryBudget() const { return memoryBudget; }

    private:

        mutable std::mutex pendingMutex;
        core::Device& device;

        // Per-submesh BLAS cache: submeshKey -> BLASEntry
        std::unordered_map<std::string, BLASEntry> blasCache;

        // Pending BLAS builds queued via notifyMeshReady
        struct PendingBLAS
        {
            std::string key;
            uint32_t vertexOffset;
            uint32_t vertexCount;
            uint32_t indexOffset;
            uint32_t indexCount;
            uint64_t geometryRevision = 0; // terrain only (VK-1742)
        };
        std::vector<PendingBLAS> pendingBLASBuilds;

        // Reverse map: (lod0VertexOffset << 32 | lod0IndexOffset) -> submeshKey
        std::unordered_map<uint64_t, std::string> geometryOffsetToSubmeshKey;

        // Terrain BLAS: tileKey -> BLASEntry
        std::unordered_map<std::string, BLASEntry> terrainBlasCache;
        std::vector<PendingBLAS> pendingTerrainBLASBuilds;
        std::unordered_map<uint64_t, std::string> terrainOffsetToTileKey;

        // TLAS
        vk::AccelerationStructureKHR tlas;
        vk::Buffer tlasBuffer;
        core::VulkanAllocation tlasAllocation;
        // VK-1905: the set that names this TLAS, in a pool of its own. It is written once and retired with the TLAS:
        // this frame's async compute work, already submitted, still has the old one bound during a rebuild.
        vk::DescriptorPool tlasDescriptorPool;
        vk::DescriptorSet tlasDescriptorSet;

        // Instance buffer (device-local)
        vk::Buffer instanceBuffer;
        core::VulkanAllocation instanceAllocation;
        uint32_t instanceBufferCapacity = 0;

        // Per-frame staging for instance upload
        struct StagingBuffer
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
            vk::DeviceSize capacity = 0;
        };
        std::array<StagingBuffer, core::MAX_FRAMES_IN_FLIGHT> instanceStagingBuffers{};

        // Scratch buffers
        ScratchBufferPool blasScratchPool;
        vk::Buffer tlasScratchBuffer;
        core::VulkanAllocation tlasScratchAllocation;
        vk::DeviceSize tlasScratchSize = 0;

        vk::DescriptorSetLayout tlasDescriptorLayout;

        uint32_t currentInstanceCount = 0;
        bool tlasBuilt = false;
        bool initialized = false;

        // ---- BLAS compaction (VK-1430) ----
        // Freshly built BLAS are built with eAllowCompaction. After the build completes
        // we query each one's compacted size, then a few frames later copy it into a
        // tightly-sized acceleration structure and free the original. Cached entries are
        // updated in place so the next TLAS build picks up the compacted device address.
        static constexpr uint32_t kCompactionQueryCapacity = 256;
        static constexpr uint32_t kMaxCompactionsPerFrame = 8;

        vk::QueryPool compactionQueryPool{};
        std::vector<uint32_t> freeCompactionSlots;

        struct PendingCompaction
        {
            std::string key;
            bool isTerrain = false;
            bool stale = false;                  // src already freed by an eviction; just recycle the slot
            vk::AccelerationStructureKHR srcAS{};
            vk::Buffer srcBuffer{};
            core::VulkanAllocation srcAlloc;
            vk::DeviceSize srcSize = 0;
            uint32_t queryIndex = 0;
            uint64_t frameQueued = 0;
        };
        std::vector<PendingCompaction> pendingCompactions;
        uint64_t compactionFrameCounter = 0;
        bool forceNextTlasRebuild = false;

        ASMemoryBudget memoryBudget;

        static std::string makeSubmeshKey(const std::string& meshPath,
                                          const std::string& submeshName,
                                          uint32_t submeshIndex);

        static uint64_t makeGeometryOffsetKey(uint32_t vertexOffset, uint32_t indexOffset);

        void destroyBLASEntry(BLASEntry& entry);
        void destroyBLASEntryImmediate(BLASEntry& entry);
        void deferTLASDestruction(vk::AccelerationStructureKHR oldTlas,
                                  vk::Buffer oldBuffer, core::VulkanAllocation oldAlloc,
                                  vk::DescriptorPool oldDescriptorPool);
        void createDescriptorLayout();
        void createTLASDescriptorSet();
        void ensureInstanceBuffer(vk::DeviceSize requiredSize);
        void ensureStagingBuffer(StagingBuffer& staging, vk::DeviceSize requiredSize);
        void ensureTlasScratch(vk::DeviceSize requiredSize);
        void insertTLASCrossFrameBarrier(vk::CommandBuffer cmd);

        // BLAS compaction helpers (VK-1430)
        void ensureCompactionQueryPool();
        void queueBlasForCompaction(vk::CommandBuffer cmd, const std::string& key,
                                    const BLASEntry& entry, bool isTerrain);
        // Marks any pending compaction whose source AS is being destroyed as stale and nulls
        // its captured src handles, so processPendingCompactions only recycles the query slot
        // and never double-frees (the cache-destroy path is the sole owner). Caller must hold
        // pendingMutex.
        void invalidatePendingCompaction(vk::AccelerationStructureKHR srcAS);

        core::DeferredDeletionQueue* deletionQueue = nullptr;
    };
}
