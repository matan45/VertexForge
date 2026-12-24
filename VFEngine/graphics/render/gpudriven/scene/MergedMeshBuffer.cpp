#include "MergedMeshBuffer.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include "../../../core/TransferManager.hpp"
#include "resource/Types.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "print/Log.hpp"
#include <material/MaterialInstanceTypes.hpp>
#include <algorithm>

static_assert(sizeof(resource::Vertex) == 64, "Vertex size must be 64 bytes for MergedMeshBuffer");

namespace render::gpudriven
{
    MergedMeshBuffer::MergedMeshBuffer(core::Device& device)
        : device(device)
    {
        transferManager = std::make_unique<core::TransferManager>(
            device, device.getQueueFamilyIndices().transferFamily.value());
    }

    MergedMeshBuffer::~MergedMeshBuffer()
    {
        cleanup();
    }

    void MergedMeshBuffer::init(uint32_t maxVertices, uint32_t maxIndices)
    {
        if (initialized) return;

        maxVertexCount = maxVertices;
        maxIndexCount = maxIndices;
        maxObjectCount = MAX_GPU_OBJECTS;

        cpuObjectData.resize(maxObjectCount);
        cpuInstanceTransforms.resize(maxInstanceCount);

        vertexAllocator.reset(maxVertexCount);
        indexAllocator.reset(maxIndexCount);

        createBuffers();

        if (!materialChangeCallbackId)
        {
            materialChangeCallbackId = material::MaterialManager::instance().registerChangeCallback(
                [this](const std::string& materialPath) {
                    pbrCache.erase(materialPath);
                    instanceToParentCache.erase(materialPath);
                    instanceOverrideCache.erase(materialPath);
                    if (!material::isInstanceFile(materialPath))
                    {
                        std::erase_if(pbrCache, [](const auto& pair) {
                            return material::isInstanceFile(pair.first);
                        });
                        std::erase_if(instanceToParentCache, [](const auto& pair) {
                            return material::isInstanceFile(pair.first);
                        });
                        std::erase_if(instanceOverrideCache, [](const auto& pair) {
                            return material::isInstanceFile(pair.first);
                        });
                    }
                });
        }

        initialized = true;

        vfLogInfo("MergedMeshBuffer initialized: {} max vertices, {} max indices, {} max objects",
                   maxVertexCount, maxIndexCount, maxObjectCount);
    }

    void MergedMeshBuffer::cleanup()
    {
        if (!initialized) return;

        if (materialChangeCallbackId)
        {
            material::MaterialManager::instance().unregisterChangeCallback(materialChangeCallbackId);
            materialChangeCallbackId = {};
        }

        pbrCache.clear();
        instanceToParentCache.clear();
        instanceOverrideCache.clear();

        device.getLogicalDevice().waitIdle();
        transferManager.reset(); // Destroy StagingRingBuffer while VulkanMemoryManager is still alive
        destroyBuffers();

        registeredMeshes.clear();
        meshPathToIndex.clear();
        allSubmeshLocations.clear();
        submeshKeyToIndex.clear();
        cpuObjectData.clear();
        cpuInstanceTransforms.clear();
        activeObjectIndices.clear();
        entityToSlot.clear();
        dirtySlots.clear();

        totalVertexCount = 0;
        totalIndexCount = 0;
        currentObjectCount = 0;
        currentInstanceCount = 0;
        activeObjectCount = 0;
        persistentMode = false;
        initialized = false;
    }

    void MergedMeshBuffer::createBuffers()
    {
        createGeometryBuffers();
        createObjectBuffers();
        createInstanceBuffers();
        createActiveIndexBuffers();
    }

    void MergedMeshBuffer::createGeometryBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();
        auto& memManager = device.getMemoryManager();

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxVertexCount * vertexStride;
            request.usage = vk::BufferUsageFlagBits::eVertexBuffer |
                vk::BufferUsageFlagBits::eTransferDst |
                vk::BufferUsageFlagBits::eStorageBuffer |
                vk::BufferUsageFlagBits::eShaderDeviceAddress |
                vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, vertexBuffer, vertexBufferAllocation, memManager);
        }

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxIndexCount * sizeof(uint32_t);
            request.usage = vk::BufferUsageFlagBits::eIndexBuffer |
                vk::BufferUsageFlagBits::eTransferDst |
                vk::BufferUsageFlagBits::eStorageBuffer |
                vk::BufferUsageFlagBits::eShaderDeviceAddress |
                vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, indexBuffer, indexBufferAllocation, memManager);
        }
    }

    void MergedMeshBuffer::createObjectBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();
        auto& memManager = device.getMemoryManager();

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxObjectCount * sizeof(GPUObjectData);
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, objectBuffer, objectBufferAllocation, memManager);
        }

        for (auto& sf : stagingFrames)
        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxObjectCount * sizeof(GPUObjectData);
            request.usage = vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, sf.objectStagingBuffer, sf.objectStagingAllocation, memManager);
            sf.objectStagingMapped = sf.objectStagingAllocation.mappedPtr;
        }
    }

    void MergedMeshBuffer::createInstanceBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();
        auto& memManager = device.getMemoryManager();

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxInstanceCount * sizeof(GPUInstanceTransform);
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, instanceTransformBuffer, instanceTransformBufferAllocation, memManager);
        }

        for (auto& sf : stagingFrames)
        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxInstanceCount * sizeof(GPUInstanceTransform);
            request.usage = vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, sf.instanceStagingBuffer, sf.instanceStagingAllocation, memManager);
            sf.instanceStagingMapped = sf.instanceStagingAllocation.mappedPtr;
        }
    }

    void MergedMeshBuffer::createActiveIndexBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();
        auto& memManager = device.getMemoryManager();

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxObjectCount * sizeof(uint32_t);
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, activeIndexBuffer, activeIndexBufferAllocation, memManager);
        }

        for (auto& sf : stagingFrames)
        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = maxObjectCount * sizeof(uint32_t);
            request.usage = vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, sf.activeIndexStagingBuffer, sf.activeIndexStagingAllocation, memManager);
            sf.activeIndexStagingMapped = sf.activeIndexStagingAllocation.mappedPtr;
        }

        activeObjectIndices.resize(maxObjectCount);
    }

    void MergedMeshBuffer::destroyBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        auto& memManager = device.getMemoryManager();

        for (auto& sf : stagingFrames)
        {
            sf.activeIndexStagingMapped = nullptr;
            core::BufferUtilities::destroyBuffer(logicalDevice, sf.activeIndexStagingBuffer, sf.activeIndexStagingAllocation, memManager);

            sf.instanceStagingMapped = nullptr;
            core::BufferUtilities::destroyBuffer(logicalDevice, sf.instanceStagingBuffer, sf.instanceStagingAllocation, memManager);

            sf.objectStagingMapped = nullptr;
            core::BufferUtilities::destroyBuffer(logicalDevice, sf.objectStagingBuffer, sf.objectStagingAllocation, memManager);
        }

        core::BufferUtilities::destroyBuffer(logicalDevice, activeIndexBuffer, activeIndexBufferAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, instanceTransformBuffer, instanceTransformBufferAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, objectBuffer, objectBufferAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, indexBuffer, indexBufferAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, vertexBuffer, vertexBufferAllocation, memManager);
    }

    void MergedMeshBuffer::uploadObjects(vk::CommandBuffer cmd)
    {
        if (currentObjectCount == 0) return;

        if (currentObjectCount > maxObjectCount)
        {
            vfLogError("MergedMeshBuffer: object count {} exceeds max {}", currentObjectCount, maxObjectCount);
            return;
        }

        peakObjectCount = std::max(peakObjectCount, currentObjectCount);

        auto& sf = stagingFrames[currentStagingFrame];

        size_t copySize = currentObjectCount * sizeof(GPUObjectData);
        std::memcpy(sf.objectStagingMapped, cpuObjectData.data(), copySize);

        vk::BufferCopy copyRegion;
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = copySize;
        cmd.copyBuffer(sf.objectStagingBuffer, objectBuffer, copyRegion);

        vk::BufferMemoryBarrier barrier;
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = objectBuffer;
        barrier.offset = 0;
        barrier.size = copySize;

        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                            {}, {}, barrier, {});

        // Upload identity active-index mapping for legacy (edit) mode
        {
            auto* indices = static_cast<uint32_t*>(sf.activeIndexStagingMapped);
            for (uint32_t i = 0; i < currentObjectCount; ++i)
                indices[i] = i;

            vk::BufferCopy idxCopy;
            idxCopy.srcOffset = 0;
            idxCopy.dstOffset = 0;
            idxCopy.size = currentObjectCount * sizeof(uint32_t);
            cmd.copyBuffer(sf.activeIndexStagingBuffer, activeIndexBuffer, idxCopy);

            vk::BufferMemoryBarrier idxBarrier;
            idxBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            idxBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
            idxBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            idxBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            idxBarrier.buffer = activeIndexBuffer;
            idxBarrier.offset = 0;
            idxBarrier.size = idxCopy.size;

            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                                {}, {}, idxBarrier, {});
        }
    }

    void MergedMeshBuffer::uploadInstances(vk::CommandBuffer cmd)
    {
        if (currentInstanceCount == 0) return;

        if (currentInstanceCount > maxInstanceCount)
        {
            vfLogError("MergedMeshBuffer: instance count {} exceeds max {}", currentInstanceCount, maxInstanceCount);
            return;
        }

        auto& sf = stagingFrames[currentStagingFrame];

        size_t copySize = currentInstanceCount * sizeof(GPUInstanceTransform);
        std::memcpy(sf.instanceStagingMapped, cpuInstanceTransforms.data(), copySize);

        vk::BufferCopy copyRegion;
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = copySize;
        cmd.copyBuffer(sf.instanceStagingBuffer, instanceTransformBuffer, copyRegion);

        vk::BufferMemoryBarrier barrier;
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = instanceTransformBuffer;
        barrier.offset = 0;
        barrier.size = copySize;

        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eTaskShaderEXT | vk::PipelineStageFlagBits::eComputeShader,
                            {}, {}, barrier, {});
    }

    const SubmeshLocation* MergedMeshBuffer::getSubmeshLocation(const std::string& meshPath,
                                                                const std::string& submeshName,
                                                                uint32_t submeshIndex) const
    {
        std::string key = makeSubmeshKey(meshPath, submeshName, submeshIndex);
        auto it = submeshKeyToIndex.find(key);
        if (it != submeshKeyToIndex.end())
            return &allSubmeshLocations[it->second];
        return nullptr;
    }

    void MergedMeshBuffer::flushPendingTransfers()
    {
        if (transferManager && transferManager->hasPendingTransfers())
            transferManager->waitAll();
    }

    uint64_t MergedMeshBuffer::residentBytes(const MergedMeshInfo& mesh) const
    {
        uint64_t bytes = 0;
        for (uint32_t i = 0; i < mesh.submeshCount; ++i)
        {
            // mesh.submeshes is a copy from reserveMesh, taken before any LOD was ready.
            const SubmeshLocation& submesh = allSubmeshLocations[mesh.firstSubmeshIndex + i];
            for (uint32_t lod = 0; lod < LOD_LEVEL_COUNT; ++lod)
            {
                if (submesh.lodStates[lod] != LODStreamState::Ready)
                    continue;
                const LODDrawInfo& info = submesh.lods[lod];
                bytes += static_cast<uint64_t>(info.vertexCount) * vertexStride;
                bytes += static_cast<uint64_t>(info.indexCount) * sizeof(uint32_t);
            }
        }
        return bytes;
    }

    void MergedMeshBuffer::appendVramRows(std::vector<memory::VramAssetRow>& out, uint64_t& meshTotal) const
    {
        out.reserve(out.size() + registeredMeshes.size());
        for (const MergedMeshInfo& mesh : registeredMeshes)
        {
            const uint64_t bytes = residentBytes(mesh);
            if (bytes == 0)
                continue; // no resident LOD → nothing streamed in yet
            out.push_back(memory::VramAssetRow{mesh.meshPath, memory::VramAssetCategory::Mesh, bytes});
            meshTotal += bytes;
        }
    }
}
