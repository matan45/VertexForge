#include "print/Log.hpp"
#include "TerrainMeshBuffer.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/TransferManager.hpp"
#include "resource/Types.hpp"

namespace render::gpudriven
{
    TerrainMeshBuffer::TerrainMeshBuffer(core::Device& device)
        : device_(device)
    {
        transferManager_ = std::make_unique<core::TransferManager>(
            device, device.getQueueFamilyIndices().transferFamily.value());
    }

    TerrainMeshBuffer::~TerrainMeshBuffer()
    {
        cleanup();
    }

    void TerrainMeshBuffer::init(bool worldHeightField,
                                  uint32_t maxVertices, uint32_t maxIndices,
                                  uint32_t maxMeshlets, uint32_t maxMeshletVertices,
                                  uint32_t maxMeshletPrimitives)
    {
        if (initialized_)
        {
            return;
        }

        // 32M uint32 elements = 128MB for weight maps
        constexpr uint32_t maxWeightMapElements = 32 * 1024 * 1024;

        // VK-1620: 16M float elements = 64MB, sized to hold heights for the same tile count the
        // weight arena holds weights for (a tile spends 8 bytes/texel on splat weights, 4 on a
        // height). Without the world-height plane the arena is never initialized, so nothing is allocated.
        constexpr uint32_t maxHeightFieldElements = 16 * 1024 * 1024;
        heightFieldEnabled_ = worldHeightField;

        const vk::BufferUsageFlags storage = vk::BufferUsageFlagBits::eStorageBuffer;
        const vk::BufferUsageFlags geometry = storage | vk::BufferUsageFlagBits::eShaderDeviceAddress |
            vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        const auto create = [this](GeometryArena& arena, const GeometryArena::Info& info)
        {
            arena.init(device_, *transferManager_, info, [this] { if (onGeometryReplaced) onGeometryReplaced(); });
        };
        create(vertexAllocator_,
               {"terrain vertices", VERTEX_STRIDE, maxVertices, geometry | vk::BufferUsageFlagBits::eVertexBuffer});
        create(indexAllocator_,
               {"terrain indices", sizeof(uint32_t), maxIndices, geometry | vk::BufferUsageFlagBits::eIndexBuffer});
        create(meshletAllocator_, {"terrain meshlets", sizeof(GPUMeshlet), maxMeshlets, storage});
        create(meshletVertexAllocator_, {"terrain meshlet vertices", sizeof(uint32_t), maxMeshletVertices, storage});
        create(meshletPrimitiveAllocator_,
               {"terrain meshlet primitives", sizeof(uint32_t), maxMeshletPrimitives, storage});
        create(weightMapAllocator_, {"terrain weights", sizeof(uint32_t), maxWeightMapElements, storage});
        if (heightFieldEnabled_)
            create(heightFieldAllocator_, {"terrain heights", sizeof(float), maxHeightFieldElements, storage});

        initialized_ = true;

        vfLogInfo("TerrainMeshBuffer initialized: up to {}M vertices, {}M indices, {}K meshlets, {}M meshlet verts/prims",
                  maxVertices / 1000000, maxIndices / 1000000, maxMeshlets / 1000, maxMeshletPrimitives / 1000000);
    }

    void TerrainMeshBuffer::cleanup()
    {
        if (!initialized_) return;

        device_.getLogicalDevice().waitIdle();
        transferManager_.reset();

        tileAllocations_.clear();
        for (GeometryArena* arena : {&heightFieldAllocator_, &weightMapAllocator_, &meshletPrimitiveAllocator_,
                                     &meshletVertexAllocator_, &meshletAllocator_, &indexAllocator_, &vertexAllocator_})
        {
            arena->cleanup();
        }

        initialized_ = false;
    }

    TerrainTileGeometry* TerrainMeshBuffer::allocateTile(
        const std::string& tileKey,
        const std::array<uint32_t, TERRAIN_LOD_LEVEL_COUNT>& vertexCounts,
        const std::array<uint32_t, TERRAIN_LOD_LEVEL_COUNT>& indexCounts,
        const std::array<uint32_t, TERRAIN_LOD_LEVEL_COUNT>& meshletCounts,
        const std::array<uint32_t, TERRAIN_LOD_LEVEL_COUNT>& meshletVertexCounts,
        const std::array<uint32_t, TERRAIN_LOD_LEVEL_COUNT>& meshletPrimitiveCounts,
        const glm::vec3& aabbMin,
        const glm::vec3& aabbMax)
    {
        if (!initialized_)
        {
            vfLogError("TerrainMeshBuffer: Not initialized");
            return nullptr;
        }

        auto it = tileAllocations_.find(tileKey);
        if (it != tileAllocations_.end())
        {
            return &it->second;
        }

        TerrainTileGeometry tile;
        tile.tileKey = tileKey;
        tile.aabbMin = aabbMin;
        tile.aabbMax = aabbMax;

        glm::vec3 center = (aabbMin + aabbMax) * 0.5f;
        float radius = glm::length(aabbMax - center);
        tile.boundingSphere = glm::vec4(center, radius);

        for (uint32_t lod = 0; lod < TERRAIN_LOD_LEVEL_COUNT; ++lod)
        {
            if (vertexCounts[lod] > 0)
            {
                std::string debugKey = tileKey + " LOD" + std::to_string(lod);
                if (!allocateLODSpace(tile.lods[lod],
                                      vertexCounts[lod], indexCounts[lod],
                                      meshletCounts[lod], meshletVertexCounts[lod],
                                      meshletPrimitiveCounts[lod], debugKey))
                {
                    // Failed - free previously allocated LODs
                    for (uint32_t prevLod = 0; prevLod < lod; ++prevLod)
                    {
                        freeLODSpace(tile.lods[prevLod]);
                    }
                    vfLogError("TerrainMeshBuffer: Failed to allocate tile {}", tileKey);
                    return nullptr;
                }
            }
        }

        auto [insertIt, success] = tileAllocations_.emplace(tileKey, std::move(tile));
        return &insertIt->second;
    }

    bool TerrainMeshBuffer::allocateLODSpace(TerrainLODGeometry& lod,
                                              uint32_t vertexCount, uint32_t indexCount,
                                              uint32_t meshletCount, uint32_t meshletVertexCount,
                                              uint32_t meshletPrimitiveCount,
                                              const std::string& debugKey)
    {
        uint32_t vertexOffset = vertexAllocator_.allocate(vertexCount);
        if (vertexOffset == FreeListAllocator::ALLOCATION_FAILED)
        {
            vfLogError("TerrainMeshBuffer: Failed to allocate {} vertices for {}", vertexCount, debugKey);
            return false;
        }

        uint32_t indexOffset = indexAllocator_.allocate(indexCount);
        if (indexOffset == FreeListAllocator::ALLOCATION_FAILED)
        {
            vertexAllocator_.free(vertexOffset, vertexCount);
            vfLogError("TerrainMeshBuffer: Failed to allocate {} indices for {}", indexCount, debugKey);
            return false;
        }

        uint32_t meshletOffset = 0;
        uint32_t meshletVertexOffset = 0;
        uint32_t meshletPrimitiveOffset = 0;

        if (meshletCount > 0)
        {
            meshletOffset = meshletAllocator_.allocate(meshletCount);
            if (meshletOffset == FreeListAllocator::ALLOCATION_FAILED)
            {
                vertexAllocator_.free(vertexOffset, vertexCount);
                indexAllocator_.free(indexOffset, indexCount);
                vfLogError("TerrainMeshBuffer: Failed to allocate {} meshlets for {}", meshletCount, debugKey);
                return false;
            }

            meshletVertexOffset = meshletVertexAllocator_.allocate(meshletVertexCount);
            if (meshletVertexOffset == FreeListAllocator::ALLOCATION_FAILED)
            {
                vertexAllocator_.free(vertexOffset, vertexCount);
                indexAllocator_.free(indexOffset, indexCount);
                meshletAllocator_.free(meshletOffset, meshletCount);
                vfLogError("TerrainMeshBuffer: Failed to allocate {} meshlet vertices for {}", meshletVertexCount, debugKey);
                return false;
            }

            meshletPrimitiveOffset = meshletPrimitiveAllocator_.allocate(meshletPrimitiveCount);
            if (meshletPrimitiveOffset == FreeListAllocator::ALLOCATION_FAILED)
            {
                vertexAllocator_.free(vertexOffset, vertexCount);
                indexAllocator_.free(indexOffset, indexCount);
                meshletAllocator_.free(meshletOffset, meshletCount);
                meshletVertexAllocator_.free(meshletVertexOffset, meshletVertexCount);
                vfLogError("TerrainMeshBuffer: Failed to allocate {} meshlet primitives for {}", meshletPrimitiveCount, debugKey);
                return false;
            }
        }

        lod.vertexOffset = vertexOffset;
        lod.vertexCount = vertexCount;
        lod.indexOffset = indexOffset;
        lod.indexCount = indexCount;
        lod.meshletOffset = meshletOffset;
        lod.meshletCount = meshletCount;
        lod.meshletVertexOffset = meshletVertexOffset;
        lod.meshletVertexCount = meshletVertexCount;
        lod.meshletPrimitiveOffset = meshletPrimitiveOffset;
        lod.meshletPrimitiveCount = meshletPrimitiveCount;
        lod.isAllocated = true;

        return true;
    }

    void TerrainMeshBuffer::freeLODSpace(TerrainLODGeometry& lod)
    {
        if (!lod.isAllocated) return;

        if (lod.vertexCount > 0)
        {
            vertexAllocator_.free(lod.vertexOffset, lod.vertexCount);
        }

        if (lod.indexCount > 0)
        {
            indexAllocator_.free(lod.indexOffset, lod.indexCount);
        }

        if (lod.meshletCount > 0)
        {
            meshletAllocator_.free(lod.meshletOffset, lod.meshletCount);
        }

        if (lod.meshletVertexCount > 0)
        {
            meshletVertexAllocator_.free(lod.meshletVertexOffset, lod.meshletVertexCount);
        }

        if (lod.meshletPrimitiveCount > 0)
        {
            meshletPrimitiveAllocator_.free(lod.meshletPrimitiveOffset, lod.meshletPrimitiveCount);
        }

        lod = TerrainLODGeometry{};
    }

    bool TerrainMeshBuffer::uploadLODVertices(const std::string& tileKey, uint32_t lodLevel,
                                               const resource::Vertex* vertices, uint32_t count)
    {
        if (!initialized_ || lodLevel >= TERRAIN_LOD_LEVEL_COUNT) return false;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return false;

        const auto& lod = it->second.lods[lodLevel];
        if (!lod.isAllocated || lod.vertexCount != count)
        {
            vfLogError("TerrainMeshBuffer: Vertex count mismatch for {} LOD{}", tileKey, lodLevel);
            return false;
        }

        uploadVertexDataAt(lod.vertexOffset, vertices, count);
        return true;
    }

    bool TerrainMeshBuffer::uploadLODIndices(const std::string& tileKey, uint32_t lodLevel,
                                              const uint32_t* indices, uint32_t count)
    {
        if (!initialized_ || lodLevel >= TERRAIN_LOD_LEVEL_COUNT) return false;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return false;

        const auto& lod = it->second.lods[lodLevel];
        if (!lod.isAllocated || lod.indexCount != count)
        {
            vfLogError("TerrainMeshBuffer: Index count mismatch for {} LOD{}", tileKey, lodLevel);
            return false;
        }

        uploadIndexDataAt(lod.indexOffset, indices, count);
        return true;
    }

    bool TerrainMeshBuffer::uploadLODMeshlets(const std::string& tileKey, uint32_t lodLevel,
                                               const GPUMeshlet* meshlets, uint32_t count,
                                               const uint32_t* meshletVertices, uint32_t meshletVertexCount,
                                               const uint32_t* meshletPrimitives, uint32_t meshletPrimitiveCount)
    {
        if (!initialized_ || lodLevel >= TERRAIN_LOD_LEVEL_COUNT) return false;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return false;

        const auto& lod = it->second.lods[lodLevel];
        if (!lod.isAllocated ||
            lod.meshletCount != count ||
            lod.meshletVertexCount != meshletVertexCount ||
            lod.meshletPrimitiveCount != meshletPrimitiveCount)
        {
            vfLogError("TerrainMeshBuffer: Meshlet data mismatch for {} LOD{}", tileKey, lodLevel);
            return false;
        }

        uploadMeshletDataAt(lod.meshletOffset, meshlets, count);
        uploadMeshletVerticesAt(lod.meshletVertexOffset, meshletVertices, meshletVertexCount);
        uploadMeshletPrimitivesAt(lod.meshletPrimitiveOffset, meshletPrimitives, meshletPrimitiveCount);

        return true;
    }

    void TerrainMeshBuffer::uploadVertexDataAt(uint32_t offset, const void* data, uint32_t vertexCount)
    {
        vk::DeviceSize byteOffset = offset * VERTEX_STRIDE;
        vk::DeviceSize byteSize = vertexCount * VERTEX_STRIDE;
        transferManager_->copyToBufferAsync(vertexAllocator_.getBuffer(), data, byteSize, byteOffset);
    }

    void TerrainMeshBuffer::uploadIndexDataAt(uint32_t offset, const uint32_t* data, uint32_t indexCount)
    {
        vk::DeviceSize byteOffset = offset * sizeof(uint32_t);
        vk::DeviceSize byteSize = indexCount * sizeof(uint32_t);
        transferManager_->copyToBufferAsync(indexAllocator_.getBuffer(), data, byteSize, byteOffset);
    }

    void TerrainMeshBuffer::uploadMeshletDataAt(uint32_t offset, const GPUMeshlet* data, uint32_t count)
    {
        vk::DeviceSize byteOffset = offset * sizeof(GPUMeshlet);
        vk::DeviceSize byteSize = count * sizeof(GPUMeshlet);
        transferManager_->copyToBufferAsync(meshletAllocator_.getBuffer(), data, byteSize, byteOffset);
    }

    void TerrainMeshBuffer::uploadMeshletVerticesAt(uint32_t offset, const uint32_t* data, uint32_t count)
    {
        vk::DeviceSize byteOffset = offset * sizeof(uint32_t);
        vk::DeviceSize byteSize = count * sizeof(uint32_t);
        transferManager_->copyToBufferAsync(meshletVertexAllocator_.getBuffer(), data, byteSize, byteOffset);
    }

    void TerrainMeshBuffer::uploadMeshletPrimitivesAt(uint32_t offset, const uint32_t* data, uint32_t count)
    {
        vk::DeviceSize byteOffset = offset * sizeof(uint32_t);
        vk::DeviceSize byteSize = count * sizeof(uint32_t);
        transferManager_->copyToBufferAsync(meshletPrimitiveAllocator_.getBuffer(), data, byteSize, byteOffset);
    }

    void TerrainMeshBuffer::freeTile(const std::string& tileKey)
    {
        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return;

        for (auto& lod : it->second.lods)
        {
            freeLODSpace(lod);
        }

        freeTileArenas(it->second);

        tileAllocations_.erase(it);
    }

    void TerrainMeshBuffer::freeTileArenas(TerrainTileGeometry& tile)
    {
        if (tile.weightMapAllocated && tile.weightMapSize > 0)
        {
            weightMapAllocator_.free(tile.weightMapOffset, tile.weightMapSize);
            tile.weightMapAllocated = false;
        }
        if (tile.heightFieldAllocated && tile.heightFieldSize > 0)
        {
            heightFieldAllocator_.free(tile.heightFieldOffset, tile.heightFieldSize);
            tile.heightFieldAllocated = false;
        }
    }

    bool TerrainMeshBuffer::allocateTileLOD(const std::string& tileKey,
                                             uint32_t lodLevel,
                                             uint32_t vertexCount,
                                             uint32_t indexCount,
                                             uint32_t meshletCount,
                                             uint32_t meshletVertexCount,
                                             uint32_t meshletPrimitiveCount,
                                             const glm::vec3& aabbMin,
                                             const glm::vec3& aabbMax)
    {
        if (!initialized_ || lodLevel >= TERRAIN_LOD_LEVEL_COUNT)
        {
            return false;
        }

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end())
        {
            TerrainTileGeometry tile;
            tile.tileKey = tileKey;
            tile.aabbMin = aabbMin;
            tile.aabbMax = aabbMax;

            glm::vec3 center = (aabbMin + aabbMax) * 0.5f;
            float radius = glm::length(aabbMax - center);
            tile.boundingSphere = glm::vec4(center, radius);

            auto [insertIt, success] = tileAllocations_.emplace(tileKey, std::move(tile));
            it = insertIt;
        }

        auto& lod = it->second.lods[lodLevel];
        if (lod.isAllocated)
        {
            return true;
        }

        std::string debugKey = tileKey + " LOD" + std::to_string(lodLevel);
        return allocateLODSpace(lod, vertexCount, indexCount,
                                meshletCount, meshletVertexCount,
                                meshletPrimitiveCount, debugKey);
    }

    void TerrainMeshBuffer::freeTileLOD(const std::string& tileKey, uint32_t lodLevel)
    {
        if (lodLevel >= TERRAIN_LOD_LEVEL_COUNT) return;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return;

        freeLODSpace(it->second.lods[lodLevel]);

        if (!it->second.hasAnyAllocation())
        {
            // VK-1613: hasAnyAllocation() only inspects LODs, so erasing here used to destroy the
            // entry — and with it weightMapOffset/weightMapSize — while the weight region was still
            // marked allocated. freeTile() is the only other place that releases it and its single
            // caller is TerrainGPUAdapter::clear(), so every streaming evict/re-add cycle leaked one
            // tile's worth of the 128 MB weight arena (~1000 cycles at High/129² resolution).
            // Releasing it here is the same thing freeTile does, and it is safe for the same reason:
            // the entry is going away, so nothing can reference the region afterwards.
            // VK-1620 added a second arena, so both now go through one helper rather than being
            // re-listed at each of the three erase sites.
            freeTileArenas(it->second);
            tileAllocations_.erase(it);
        }
    }

    const TerrainTileGeometry* TerrainMeshBuffer::getTileGeometry(const std::string& tileKey) const
    {
        auto it = tileAllocations_.find(tileKey);
        return (it != tileAllocations_.end()) ? &it->second : nullptr;
    }

    void TerrainMeshBuffer::flushPendingTransfers()
    {
        if (transferManager_)
        {
            transferManager_->waitAll();
        }
    }

    void TerrainMeshBuffer::clear()
    {
        for (auto& [key, tile] : tileAllocations_)
        {
            for (auto& lod : tile.lods)
            {
                freeLODSpace(lod);
            }
            freeTileArenas(tile);
        }
        tileAllocations_.clear();
    }

    uint32_t TerrainMeshBuffer::allocateWeightMap(const std::string& tileKey, uint32_t sizeBytes)
    {
        if (!initialized_) return FreeListAllocator::ALLOCATION_FAILED;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return FreeListAllocator::ALLOCATION_FAILED;

        auto& tile = it->second;

        if (tile.weightMapAllocated)
        {
            uint32_t newElements = (sizeBytes + 3) / 4;
            if (tile.weightMapSize == newElements)
            {
                return tile.weightMapOffset;
            }
            weightMapAllocator_.free(tile.weightMapOffset, tile.weightMapSize);
            tile.weightMapAllocated = false;
        }

        uint32_t elementCount = (sizeBytes + 3) / 4; // Round up to uint32 alignment
        uint32_t offset = weightMapAllocator_.allocate(elementCount);
        // Asked again in every frame: the adapter reports it, once per tile.
        if (offset == FreeListAllocator::ALLOCATION_FAILED) return offset;

        tile.weightMapOffset = offset;
        tile.weightMapSize = elementCount;
        tile.weightMapAllocated = true;

        return offset;
    }

    bool TerrainMeshBuffer::uploadWeightMapData(const std::string& tileKey, const void* data, uint32_t sizeBytes)
    {
        if (!initialized_) return false;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end() || !it->second.weightMapAllocated) return false;

        vk::DeviceSize byteOffset = static_cast<vk::DeviceSize>(it->second.weightMapOffset) * sizeof(uint32_t);
        transferManager_->copyToBufferAsync(weightMapAllocator_.getBuffer(), data, sizeBytes, byteOffset);
        return true;
    }

    // VK-1620 heightfield arena. A deliberate clone of the weight-map pair above rather than a
    // shared template: the two differ in element type and in the "feature off" early-out, and the
    // weight-map versions are load-bearing enough that folding them together to save a dozen lines
    // would put the splat upload at risk for no benefit.
    uint32_t TerrainMeshBuffer::allocateHeightField(const std::string& tileKey, uint32_t sizeBytes)
    {
        if (!initialized_ || !heightFieldEnabled_) return FreeListAllocator::ALLOCATION_FAILED;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end()) return FreeListAllocator::ALLOCATION_FAILED;

        auto& tile = it->second;

        uint32_t elementCount = (sizeBytes + 3) / 4; // Round up to float alignment
        if (tile.heightFieldAllocated)
        {
            if (tile.heightFieldSize == elementCount)
            {
                return tile.heightFieldOffset;
            }
            heightFieldAllocator_.free(tile.heightFieldOffset, tile.heightFieldSize);
            tile.heightFieldAllocated = false;
        }

        uint32_t offset = heightFieldAllocator_.allocate(elementCount);
        if (offset == FreeListAllocator::ALLOCATION_FAILED) return offset; // reported like the weight map's

        tile.heightFieldOffset = offset;
        tile.heightFieldSize = elementCount;
        tile.heightFieldAllocated = true;

        return offset;
    }

    bool TerrainMeshBuffer::uploadHeightFieldData(const std::string& tileKey, const void* data, uint32_t sizeBytes)
    {
        if (!initialized_ || !heightFieldEnabled_) return false;

        auto it = tileAllocations_.find(tileKey);
        if (it == tileAllocations_.end() || !it->second.heightFieldAllocated) return false;

        vk::DeviceSize byteOffset = static_cast<vk::DeviceSize>(it->second.heightFieldOffset) * sizeof(float);
        transferManager_->copyToBufferAsync(heightFieldAllocator_.getBuffer(), data, sizeBytes, byteOffset);
        return true;
    }

}
