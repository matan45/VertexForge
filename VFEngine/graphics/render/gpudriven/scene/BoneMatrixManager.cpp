#include "BoneMatrixManager.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../../core/PipelineUtilities.hpp"
#include "print/Log.hpp"
#include "../GPUDrivenTypes.hpp"
#include <algorithm>
#include <cstring>


namespace render::gpudriven
{
    BoneMatrixManager::BoneMatrixManager(core::Device& device)
        : device(device)
    {
    }

    BoneMatrixManager::~BoneMatrixManager()
    {
        cleanup();
    }

    void BoneMatrixManager::init()
    {
        if (initialized)
        {
            return;
        }

        maxBoneMatrices = MAX_BONES_PER_OBJECT * MAX_ANIMATED_OBJECTS;
        cpuBoneMatrices.resize(maxBoneMatrices, glm::mat4(1.0f));
        ranges.reset(maxBoneMatrices);

        vfLogDebug("BoneMatrixManager: Initializing with {} max bone matrices ({} MB)",
                   maxBoneMatrices, (maxBoneMatrices * sizeof(glm::mat4)) / (1024 * 1024));

        createBuffers();
        createDescriptorSetLayout();
        createDescriptorPool();
        allocateDescriptorSet();
        updateDescriptor();

        // Initialize GPU buffer with identity matrices
        // This is critical - without this, the GPU buffer contains garbage
        // which causes animated meshes to render with corrupt vertex positions
        initializeGPUBuffer();

        initialized = true;
    }

    void BoneMatrixManager::cleanup()
    {
        if (!initialized)
        {
            return;
        }

        vk::Device vkDevice = device.getLogicalDevice();
        vkDevice.waitIdle();

        if (descriptorPool)
        {
            vkDevice.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }

        if (descriptorSetLayout)
        {
            vkDevice.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        destroyBuffers();

        ranges.reset(0);
        dirtyEntities.clear();
        reportedEntities.clear();
        cpuBoneMatrices.clear();

        initialized = false;
    }

    void BoneMatrixManager::createBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();
        auto& memManager = device.getMemoryManager();

        vk::DeviceSize bufferSize = maxBoneMatrices * sizeof(glm::mat4);

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = bufferSize;
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer |
                vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, boneBuffer, boneBufferAllocation, memManager);
        }

        for (auto& sf : stagingFrames)
        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = bufferSize;
            request.usage = vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, sf.buffer, sf.allocation, memManager);
            sf.mapped = sf.allocation.mappedPtr;
        }

        vfLogDebug("BoneMatrixManager: Created bone buffers ({} MB each, {} staging frames)",
                   bufferSize / (1024 * 1024), core::MAX_FRAMES_IN_FLIGHT);
    }

    void BoneMatrixManager::destroyBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        auto& memManager = device.getMemoryManager();

        for (auto& sf : stagingFrames)
        {
            sf.mapped = nullptr;
            core::BufferUtilities::destroyBuffer(logicalDevice, sf.buffer, sf.allocation, memManager);
        }

        core::BufferUtilities::destroyBuffer(logicalDevice, boneBuffer, boneBufferAllocation, memManager);
    }

    void BoneMatrixManager::initializeGPUBuffer()
    {
        size_t bufferSize = maxBoneMatrices * sizeof(glm::mat4);
        // Use first staging frame for initialization
        auto& sf = stagingFrames[0];
        std::memcpy(sf.mapped, cpuBoneMatrices.data(), bufferSize);

        vk::Device vkDevice = device.getLogicalDevice();
        vk::CommandPool cmdPool = device.getStagingCommandPool();

        vk::CommandBufferAllocateInfo allocInfo{};
        allocInfo.level = vk::CommandBufferLevel::ePrimary;
        allocInfo.commandPool = cmdPool;
        allocInfo.commandBufferCount = 1;

        vk::CommandBuffer commandBuffer = vkDevice.allocateCommandBuffers(allocInfo)[0];

        vk::CommandBufferBeginInfo beginInfo{};
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        commandBuffer.begin(beginInfo);

        vk::BufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = bufferSize;
        commandBuffer.copyBuffer(sf.buffer, boneBuffer, copyRegion);

        commandBuffer.end();

        vk::SubmitInfo submitInfo{};
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commandBuffer;

        device.submitGraphics(submitInfo);
        device.waitGraphicsIdle();

        vkDevice.freeCommandBuffers(cmdPool, 1, &commandBuffer);

    }

    void BoneMatrixManager::createDescriptorSetLayout()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorSetLayoutBinding boneBinding{};
        boneBinding.binding = 0;
        boneBinding.descriptorType = vk::DescriptorType::eStorageBuffer;
        boneBinding.descriptorCount = 1;
        boneBinding.stageFlags = vk::ShaderStageFlagBits::eMeshEXT |
            vk::ShaderStageFlagBits::eVertex |
            vk::ShaderStageFlagBits::eCompute;
        boneBinding.pImmutableSamplers = nullptr;

        descriptorSetLayout = core::PipelineUtilities::createUpdateAfterBindLayout(
            vkDevice, &boneBinding, 1);
    }

    void BoneMatrixManager::createDescriptorPool()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorPoolSize poolSize{};
        poolSize.type = vk::DescriptorType::eStorageBuffer;
        poolSize.descriptorCount = 1;

        descriptorPool = core::PipelineUtilities::createUpdateAfterBindPool(
            vkDevice, 1, &poolSize, 1);
    }

    void BoneMatrixManager::allocateDescriptorSet()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        std::vector<vk::DescriptorSet> sets = vkDevice.allocateDescriptorSets(allocInfo);
        descriptorSet = sets[0];

    }

    void BoneMatrixManager::updateDescriptor()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = boneBuffer;
        bufferInfo.offset = 0;
        bufferInfo.range = VK_WHOLE_SIZE;

        vk::WriteDescriptorSet descriptorWrite{};
        descriptorWrite.dstSet = descriptorSet;
        descriptorWrite.dstBinding = 0;
        descriptorWrite.dstArrayElement = 0;
        descriptorWrite.descriptorType = vk::DescriptorType::eStorageBuffer;
        descriptorWrite.descriptorCount = 1;
        descriptorWrite.pBufferInfo = &bufferInfo;

        vkDevice.updateDescriptorSets(1, &descriptorWrite, 0, nullptr);
    }

    uint32_t BoneMatrixManager::allocate(entt::entity entity, uint32_t boneCount)
    {
        if (!initialized)
        {
            vfLogError("BoneMatrixManager: Cannot allocate before initialization");
            return INVALID_BONE_OFFSET;
        }

        if (const AnimatedObjectBoneData* data = ranges.allocate(entity, boneCount))
        {
            return data->boneMatrixOffset;
        }

        // Asked again every frame.
        if (reportedEntities.insert(entity).second)
        {
            vfLogWarning("BoneMatrixManager: No room for the {} bones of entity {} (at most {} per object and {} in "
                         "total), so it is drawn in its bind pose",
                         boneCount, static_cast<uint32_t>(entity), MAX_BONES_PER_OBJECT, maxBoneMatrices);
        }
        return INVALID_BONE_OFFSET;
    }

    uint32_t BoneMatrixManager::getBoneOffset(entt::entity entity) const
    {
        const AnimatedObjectBoneData* data = ranges.find(entity);
        return data ? data->boneMatrixOffset : INVALID_BONE_OFFSET;
    }

    void BoneMatrixManager::updateBoneMatrices(entt::entity entity, const std::vector<glm::mat4>& matrices)
    {
        AnimatedObjectBoneData* found = ranges.find(entity);
        if (!found)
        {
            vfLogWarning("BoneMatrixManager: No allocation for entity {}", static_cast<uint32_t>(entity));
            return;
        }

        AnimatedObjectBoneData& data = *found;

        if (matrices.size() > data.boneCount)
        {
            vfLogWarning("BoneMatrixManager: Matrix count {} exceeds allocation {} for entity {}",
                          matrices.size(), data.boneCount, static_cast<uint32_t>(entity));
            return;
        }

        uint32_t offset = data.boneMatrixOffset;
        for (size_t i = 0; i < matrices.size(); ++i)
        {
            cpuBoneMatrices[offset + i] = matrices[i];
        }

        data.atBindPose = false;
        markDirty(entity, data);
    }

    void BoneMatrixManager::resetToBindPose(entt::entity entity)
    {
        AnimatedObjectBoneData* found = ranges.find(entity);
        if (!found)
        {
            return;
        }

        // Once per pose loss: the identity palette stays in place until a pose is uploaded again.
        AnimatedObjectBoneData& data = *found;
        if (data.atBindPose)
        {
            return;
        }

        std::fill_n(cpuBoneMatrices.begin() + data.boneMatrixOffset, data.boneCount, glm::mat4(1.0f));
        data.atBindPose = true;
        markDirty(entity, data);
    }

    void BoneMatrixManager::markDirty(entt::entity entity, AnimatedObjectBoneData& data)
    {
        if (!data.dirty)
        {
            data.dirty = true;
            dirtyEntities.push_back(entity);
        }
        else if (std::find(dirtyEntities.begin(), dirtyEntities.end(), entity) == dirtyEntities.end())
        {
            dirtyEntities.push_back(entity);
        }
    }

    void BoneMatrixManager::uploadToGPU(vk::CommandBuffer cmd)
    {
        if (!initialized || dirtyEntities.empty())
        {
            return;
        }

        auto& sf = stagingFrames[currentStagingFrame];

        std::vector<vk::BufferCopy> copyRegions;
        copyRegions.reserve(dirtyEntities.size());

        for (entt::entity entity : dirtyEntities)
        {
            AnimatedObjectBoneData* found = ranges.find(entity);
            if (!found) continue;

            AnimatedObjectBoneData& data = *found;
            uint32_t offset = data.boneMatrixOffset;
            uint32_t count = data.boneCount;

            size_t copyOffset = offset * sizeof(glm::mat4);
            size_t copySize = count * sizeof(glm::mat4);
            std::memcpy(static_cast<char*>(sf.mapped) + copyOffset,
                        &cpuBoneMatrices[offset],
                        copySize);

            vk::BufferCopy region{};
            region.srcOffset = copyOffset;
            region.dstOffset = copyOffset;
            region.size = copySize;
            copyRegions.push_back(region);

            data.dirty = false;
        }

        if (!copyRegions.empty())
        {
            cmd.copyBuffer(sf.buffer, boneBuffer, copyRegions);
        }

        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = boneBuffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eMeshShaderEXT | vk::PipelineStageFlagBits::eVertexShader |
            vk::PipelineStageFlagBits::eComputeShader,
            {},
            {},
            barrier,
            {}
        );

        dirtyEntities.clear();
    }
}
