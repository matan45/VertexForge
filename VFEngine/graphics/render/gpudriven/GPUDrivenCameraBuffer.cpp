#include "GPUDrivenCameraBuffer.hpp"
#include "scene/IndirectBatchManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../common/UniformBufferUpdate.hpp"
#include "math/Frustum.hpp"
#include <glm/gtc/matrix_transform.hpp>

namespace render::gpudriven
{
    GPUDrivenCameraBuffer::GPUDrivenCameraBuffer(core::Device& device, core::SwapChain& swapChain)
        : device(device)
        , swapChain(swapChain)
    {
    }

    GPUDrivenCameraBuffer::~GPUDrivenCameraBuffer()
    {
        cleanup();
    }

    void GPUDrivenCameraBuffer::init()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();

        core::BufferInfoRequest request(logicalDevice, physicalDevice);
        request.size = sizeof(GPUCameraData);
        request.usage = vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eTransferDst;
        request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::BufferUtilities::createBuffer(request, buffer, allocation, device.getMemoryManager());
        createDescriptorSet();
    }

    void GPUDrivenCameraBuffer::createDescriptorSet()
    {
        const auto& logicalDevice = device.getLogicalDevice();

        vk::DescriptorSetLayoutBinding binding{};
        binding.descriptorType = vk::DescriptorType::eUniformBuffer;
        binding.descriptorCount = 1;
        binding.stageFlags = vk::ShaderStageFlagBits::eTaskEXT | vk::ShaderStageFlagBits::eMeshEXT |
                             vk::ShaderStageFlagBits::eFragment;
        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;
        descriptorSetLayout = logicalDevice.createDescriptorSetLayout(layoutInfo);

        const vk::DescriptorPoolSize poolSize{vk::DescriptorType::eUniformBuffer, 1};
        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        descriptorPool = logicalDevice.createDescriptorPool(poolInfo);

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;
        descriptorSet = logicalDevice.allocateDescriptorSets(allocInfo)[0];

        const vk::DescriptorBufferInfo bufferInfo{buffer, 0, sizeof(GPUCameraData)};
        vk::WriteDescriptorSet write{};
        write.dstSet = descriptorSet;
        write.descriptorCount = 1;
        write.descriptorType = vk::DescriptorType::eUniformBuffer;
        write.pBufferInfo = &bufferInfo;
        logicalDevice.updateDescriptorSets(write, {});
    }

    void GPUDrivenCameraBuffer::cleanup()
    {
        const auto& logicalDevice = device.getLogicalDevice();

        if (descriptorPool) logicalDevice.destroyDescriptorPool(descriptorPool);
        if (descriptorSetLayout) logicalDevice.destroyDescriptorSetLayout(descriptorSetLayout);
        descriptorPool = nullptr;
        descriptorSetLayout = nullptr;
        descriptorSet = nullptr;

        core::BufferUtilities::destroyBuffer(logicalDevice, buffer, allocation, device.getMemoryManager());
    }

    void GPUDrivenCameraBuffer::update(const CameraUpdateParams& params)
    {
        glm::mat4 viewProjection = params.projection * params.view;

        data.view = params.view;
        data.projection = params.projection;
        data.viewProjection = viewProjection;
        data.invViewProjection = glm::inverse(viewProjection);
        data.prevViewProjection = storedPrevViewProjection;

        data.cameraPosition = glm::vec4(params.cameraPosition, params.nearPlane);

        float screenW = (params.screenWidth > 0)
            ? static_cast<float>(params.screenWidth)
            : static_cast<float>(swapChain.getSwapchainExtent().width);
        float screenH = (params.screenHeight > 0)
            ? static_cast<float>(params.screenHeight)
            : static_cast<float>(swapChain.getSwapchainExtent().height);
        data.screenParams = glm::vec4(screenW, screenH, 1.0f / screenW, 1.0f / screenH);

        extractFrustumPlanes(viewProjection, data.frustumPlanes);

        data.farPlane = params.farPlane;
        data.objectCount = params.objectCount;
        data.hiZMipLevels = params.hiZMipLevels;
        data.frameIndex = frameIndex++;

        data.enableFrustumCulling = params.frustumCullingEnabled ? 1 : 0;
        data.enableOcclusionCulling = (params.occlusionCullingEnabled && params.hiZMipLevels > 0) ? 1 : 0;
        data.enableLODSelection = params.lodSelectionEnabled
            ? (params.lodCrossfadeEnabled ? LOD_SELECTION_WITH_CROSSFADE : LOD_SELECTION_ENABLED)
            : LOD_SELECTION_DISABLED;
        data.batchCount = params.batchManager ? params.batchManager->getBatchCount() : 1;

        data.commandsPerBatch = params.batchManager ? params.batchManager->getCommandsPerBatch() : MAX_DRAW_COMMANDS;
        data.shaderGroupCount = params.batchManager ? params.batchManager->getShaderGroupCount() : MAX_SHADER_GROUPS;
        data.enableDistanceCulling = params.distanceCullingEnabled ? 1 : 0;
        data.globalLodBias = params.globalLodBias;

        const float* d = params.categoryDistances;
        data.categoryDistSq0 = glm::vec4(d[0] * d[0], d[1] * d[1], d[2] * d[2], d[3] * d[3]);
        data.categoryDistSq1 = glm::vec4(d[4] * d[4], d[5] * d[5], d[6] * d[6], params.shadowDistanceMultiplier);

        data.cullExtra = glm::uvec4(params.cullingMask, 0u, 0u, 0u);

        storedPrevViewProjection = viewProjection;
    }

    void GPUDrivenCameraBuffer::recordUpload(vk::CommandBuffer cmd) const
    {
        common::recordUniformUpdate(cmd, buffer, data,
                                    vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eTaskShaderEXT |
                                    vk::PipelineStageFlagBits::eMeshShaderEXT |
                                    vk::PipelineStageFlagBits::eFragmentShader |
                                    vk::PipelineStageFlagBits::eComputeShader);
    }

    void GPUDrivenCameraBuffer::extractFrustumPlanes(const glm::mat4& viewProjection, glm::vec4 planes[6])
    {
        math::extractFrustumPlanes(viewProjection, planes);
    }
}
