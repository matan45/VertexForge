#pragma once
#include "IBLTypes.hpp"
#include "../common/PerImageBuffer.hpp"
#include <glm/glm.hpp>
#include <memory>
#include <vector>

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
    struct OffscreenResources;
}

namespace render::ibl
{
    class SkyboxRenderer
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        core::OffscreenResources& offscreenResources;

        std::shared_ptr<core::Shader> skyboxShader;
        vk::Pipeline graphicsPipeline;
        vk::Buffer vertexBuffer;
        core::VulkanAllocation vertexBufferAllocation;
        // One camera and set per swapchain image: the frames in flight still read the previous one (VK-1906).
        common::PerImageBuffer uniformBuffers;
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        std::vector<vk::DescriptorSet> descriptorSets;
        vk::DescriptorPool descriptorPool;
        ImageData skyboxImage;

        // Camera matrices (set via setCameraMatrices)
        glm::mat4 viewMatrix{1.0f};
        glm::mat4 projectionMatrix{1.0f};
        bool isDisplay = false;
        bool initialized = false;

    public:
        explicit SkyboxRenderer(core::Device& device, core::SwapChain& swapChain,
                                core::OffscreenResources& offscreenResources);
        ~SkyboxRenderer() = default;

        void init(const ImageData& irradianceCube);
        // After a swapchain recreation, with the GPU idle: the buffers and sets follow the image count.
        void recreate();
        void cleanUp();
        void cleanUpShader();

        void renderSkyGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        void renderToTarget(const vk::CommandBuffer& commandBuffer,
                            const SkyboxTargetParams& target,
                            vk::DescriptorSet targetDescriptorSet) const;
        vk::DescriptorSet createExternalDescriptorSet(vk::Buffer externalCameraUBO,
                                                      vk::DescriptorPool externalPool) const;

        bool isInitialized() const { return initialized; }

        // Set camera matrices directly - works with both EditorCamera and CameraComponent
        void setCameraMatrices(const glm::mat4& view, const glm::mat4& projection)
        {
            viewMatrix = view;
            projectionMatrix = projection;
            isDisplay = true;
        }

        void disable()
        {
            isDisplay = false;
        }

        bool isDisplaying() const { return isDisplay; }

    private:
        void createFrameResources();
        void destroyFrameResources();
        void updateUniformBuffer(uint32_t imageIndex, const glm::mat4& viewMatrix,
                                 const glm::mat4& projectionMatrix) const;
    };
}
