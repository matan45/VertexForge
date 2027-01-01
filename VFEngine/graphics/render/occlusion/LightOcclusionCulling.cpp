#include "LightOcclusionCulling.hpp"
#include "HiZBuffer.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/Shader.hpp"
#include "../../core/PipelineUtilities.hpp"
#include "../common/UniformBufferUpdate.hpp"
#include "print/Log.hpp"

namespace render::occlusion
{

    LightOcclusionCulling::LightOcclusionCulling(core::Device& device, core::SwapChain& swapChain)
        : device(device), swapChain(swapChain), visibilityReadback(device)
    {
    }

    LightOcclusionCulling::~LightOcclusionCulling()
    {
        cleanup();
    }

    void LightOcclusionCulling::init(HiZBuffer* hiZ)
    {
        hiZBuffer = hiZ;

        createBuffers(INITIAL_MAX_LIGHTS);
        createComputePipeline();
        createDescriptorSets();

        initialized = true;
        vfLogInfo("Light occlusion culling initialized with max {} lights", INITIAL_MAX_LIGHTS);
    }

    void LightOcclusionCulling::createBuffers(uint32_t maxLights)
    {
        maxLightCount = maxLights;
        auto& memManager = device.getMemoryManager();

        core::BufferInfoRequest boundsRequest(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            sizeof(GPULightBounds) * maxLights,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        core::BufferUtilities::createBuffer(boundsRequest, lightBoundsBuffer, lightBoundsAllocation, memManager);

        core::BufferInfoRequest visRequest(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            sizeof(uint32_t) * maxLights,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
            vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        core::BufferUtilities::createBuffer(visRequest, visibilityBuffer, visibilityAllocation, memManager);

        core::BufferInfoRequest cameraRequest(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            sizeof(LightCullCameraData),
            vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        core::BufferUtilities::createBuffer(cameraRequest, cameraBuffer, cameraAllocation, memManager);

        visibilityReadback.create(sizeof(uint32_t) * maxLights, vk::MemoryPropertyFlagBits::eHostVisible |
                                                                    vk::MemoryPropertyFlagBits::eHostCoherent);

        needsDescriptorUpdate = true;
    }

    void LightOcclusionCulling::createComputePipeline()
    {
        shader = std::make_unique<core::Shader>(device);
        shader->readShader("../../resources/shaders/hiz/light_occlusion_cull.glsl");

        const auto& stages = shader->getShaderStages();
        if (stages.empty())
        {
            vfLogError("Failed to load light occlusion culling shader: {}", shader->getLastCompilationError());
            return;
        }

        std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};

        bindings[0].binding = 0;
        bindings[0].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = vk::ShaderStageFlagBits::eCompute;

        bindings[1].binding = 1;
        bindings[1].descriptorType = vk::DescriptorType::eStorageBuffer;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = vk::ShaderStageFlagBits::eCompute;

        bindings[2].binding = 2;
        bindings[2].descriptorType = vk::DescriptorType::eStorageBuffer;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = vk::ShaderStageFlagBits::eCompute;

        bindings[3].binding = 3;
        bindings[3].descriptorType = vk::DescriptorType::eUniformBuffer;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags = vk::ShaderStageFlagBits::eCompute;

        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
        layoutInfo.pBindings = bindings.data();
        descriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);

        vk::PipelineLayoutCreateInfo pipelineLayoutInfo{};
        pipelineLayoutInfo.setLayoutCount = 1;
        pipelineLayoutInfo.pSetLayouts = &descriptorSetLayout;
        pipelineLayout = device.getLogicalDevice().createPipelineLayout(pipelineLayoutInfo);

        vk::ComputePipelineCreateInfo pipelineInfo{};
        pipelineInfo.stage = stages[0];
        pipelineInfo.layout = pipelineLayout;

        cullPipeline = core::PipelineUtilities::createComputePipeline(device.getLogicalDevice(), pipelineInfo);
    }

    void LightOcclusionCulling::createDescriptorSets()
    {
        std::array<vk::DescriptorPoolSize, 3> poolSizes{};
        poolSizes[0].type = vk::DescriptorType::eCombinedImageSampler;
        poolSizes[0].descriptorCount = 1;
        poolSizes[1].type = vk::DescriptorType::eStorageBuffer;
        poolSizes[1].descriptorCount = 2;
        poolSizes[2].type = vk::DescriptorType::eUniformBuffer;
        poolSizes[2].descriptorCount = 1;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();
        descriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;
        descriptorSet = device.getLogicalDevice().allocateDescriptorSets(allocInfo)[0];

        needsDescriptorUpdate = true;
    }

    void LightOcclusionCulling::resizeBuffers(uint32_t newMaxLights)
    {
        device.getLogicalDevice().waitIdle();

        auto& memManager = device.getMemoryManager();
        const auto& logicalDevice = device.getLogicalDevice();

        core::BufferUtilities::destroyBuffer(logicalDevice, lightBoundsBuffer, lightBoundsAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, visibilityBuffer, visibilityAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, cameraBuffer, cameraAllocation, memManager);

        createBuffers(newMaxLights);

        vfLogInfo("Light occlusion culling buffers resized to {} lights", newMaxLights);
    }

    void LightOcclusionCulling::updateLights(const std::vector<GPULightBounds>& lights)
    {
        if (lights.empty())
        {
            currentLightCount = 0;
            lightEntityIds.clear();
            uploadPending = false;
            return;
        }

        if (lights.size() > maxLightCount)
        {
            resizeBuffers(static_cast<uint32_t>(lights.size() * 2));
        }

        currentLightCount = static_cast<uint32_t>(lights.size());

        lightEntityIds.resize(lights.size());
        for (size_t i = 0; i < lights.size(); ++i)
            lightEntityIds[i] = lights[i].entityId;

        pendingLights = lights;
        uploadPending = true;
    }

    bool LightOcclusionCulling::recordLightUpload(vk::CommandBuffer cmd)
    {
        if (!uploadPending || currentLightCount == 0)
        {
            return false;
        }

        common::recordBufferUpdate(cmd, lightBoundsBuffer, pendingLights.data(),
                                   sizeof(GPULightBounds) * pendingLights.size(),
                                   vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);

        uploadPending = false;
        return true;
    }

    void LightOcclusionCulling::updateCamera(const glm::mat4& viewProj, const glm::vec3& cameraPos, float nearPlane)
    {
        cameraData.viewProj = viewProj;
        cameraData.screenSize = glm::vec4(
            static_cast<float>(swapChain.getSwapchainExtent().width),
            static_cast<float>(swapChain.getSwapchainExtent().height),
            1.0f / static_cast<float>(swapChain.getSwapchainExtent().width),
            1.0f / static_cast<float>(swapChain.getSwapchainExtent().height)
        );
        cameraData.cameraPos = glm::vec4(cameraPos, nearPlane);
        cameraData.lightCount = currentLightCount;
        cameraData.hiZMipLevels = hiZBuffer ? hiZBuffer->getMipLevels() : 1;
        cameraData.padding0 = 0;
        cameraData.padding1 = 0;
    }

    void LightOcclusionCulling::cull(vk::CommandBuffer cmd)
    {
        if (!initialized || currentLightCount == 0 || !hiZBuffer || !hiZBuffer->isInitialized())
        {
            return;
        }

        common::recordUniformUpdate(cmd, cameraBuffer, cameraData, vk::PipelineStageFlagBits::eComputeShader);

        // The Hi-Z image is only recreated while the GPU is idle, so no submitted work reads the set by now.
        if (needsDescriptorUpdate || boundHiZGeneration != hiZBuffer->getGeneration())
        {
            vk::DescriptorImageInfo hiZInfo{};
            hiZInfo.sampler = hiZBuffer->getHiZSampler();
            hiZInfo.imageView = hiZBuffer->getHiZImageView();
            hiZInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;

            vk::DescriptorBufferInfo boundsInfo{};
            boundsInfo.buffer = lightBoundsBuffer;
            boundsInfo.offset = 0;
            boundsInfo.range = sizeof(GPULightBounds) * maxLightCount;

            vk::DescriptorBufferInfo visInfo{};
            visInfo.buffer = visibilityBuffer;
            visInfo.offset = 0;
            visInfo.range = sizeof(uint32_t) * maxLightCount;

            vk::DescriptorBufferInfo camInfo{};
            camInfo.buffer = cameraBuffer;
            camInfo.offset = 0;
            camInfo.range = sizeof(LightCullCameraData);

            std::array<vk::WriteDescriptorSet, 4> writes{};

            writes[0].dstSet = descriptorSet;
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            writes[0].pImageInfo = &hiZInfo;

            writes[1].dstSet = descriptorSet;
            writes[1].dstBinding = 1;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[1].pBufferInfo = &boundsInfo;

            writes[2].dstSet = descriptorSet;
            writes[2].dstBinding = 2;
            writes[2].descriptorCount = 1;
            writes[2].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[2].pBufferInfo = &visInfo;

            writes[3].dstSet = descriptorSet;
            writes[3].dstBinding = 3;
            writes[3].descriptorCount = 1;
            writes[3].descriptorType = vk::DescriptorType::eUniformBuffer;
            writes[3].pBufferInfo = &camInfo;

            device.getLogicalDevice().updateDescriptorSets(writes, {});
            needsDescriptorUpdate = false;
            boundHiZGeneration = hiZBuffer->getGeneration();
        }

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, cullPipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipelineLayout, 0, descriptorSet, {});

        uint32_t groupCount = (currentLightCount + LIGHT_CULL_WORKGROUP_SIZE - 1) / LIGHT_CULL_WORKGROUP_SIZE;
        cmd.dispatch(groupCount, 1, 1);

        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eShaderRead;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = visibilityBuffer;
        barrier.offset = 0;
        barrier.size = sizeof(uint32_t) * currentLightCount;

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eComputeShader,
            vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader,
            {}, {}, barrier, {}
        );
    }

    void LightOcclusionCulling::copyResultsToStaging(vk::CommandBuffer cmd)
    {
        if (currentLightCount == 0)
        {
            return;
        }

        const uint32_t slot = visibilityReadback.recordCopy(cmd, visibilityBuffer, sizeof(uint32_t) * currentLightCount);
        copiedLightIds[slot] = lightEntityIds;
    }

    bool LightOcclusionCulling::readResults()
    {
        const std::optional<uint32_t> slot = visibilityReadback.takeFinished();
        if (!slot) return false;

        visibleLightIds.clear();
        occludedLightIds.clear();

        const std::vector<uint32_t>& lightIds = copiedLightIds[*slot];
        const auto* visibility = static_cast<const uint32_t*>(visibilityReadback.data(*slot));
        for (size_t i = 0; i < lightIds.size(); ++i)
            (visibility[i] != 0 ? visibleLightIds : occludedLightIds).insert(lightIds[i]);
        return true;
    }

    bool LightOcclusionCulling::isLightVisible(uint32_t entityId) const
    {
        return visibleLightIds.contains(entityId);
    }

    void LightOcclusionCulling::cleanup()
    {
        if (!initialized)
        {
            return;
        }

        auto logicalDevice = device.getLogicalDevice();
        auto& memManager = device.getMemoryManager();

        logicalDevice.destroyPipeline(cullPipeline);
        logicalDevice.destroyPipelineLayout(pipelineLayout);
        logicalDevice.destroyDescriptorPool(descriptorPool);
        logicalDevice.destroyDescriptorSetLayout(descriptorSetLayout);

        core::BufferUtilities::destroyBuffer(logicalDevice, lightBoundsBuffer, lightBoundsAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, visibilityBuffer, visibilityAllocation, memManager);
        core::BufferUtilities::destroyBuffer(logicalDevice, cameraBuffer, cameraAllocation, memManager);
        visibilityReadback.destroy();

        shader.reset();
        initialized = false;

    }
}
