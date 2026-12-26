#pragma once

#include "../billboard/VFXBillboardTypes.hpp"
#include "vfx/VFXBlendMode.hpp"
#include "../../common/PerImageBuffer.hpp"
#include "../../common/PerImageInstanceBuffers.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include <memory>
#include <vector>
#include <string>

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
    class Texture;
    class TextureReloadSource;
    struct OffscreenResources;
}

namespace render::vfx
{
    struct VFXRibbonPreviewPushConstants
    {
        float alphaClipThreshold = 0.1f;
        uint32_t blendMode = 0;
        float ribbonWidth = 1.0f;
        float glowColorR = 1.0f;
        float glowColorG = 1.0f;
        float glowColorB = 1.0f;
        float emissiveIntensity = 1.0f;
        float uvScrollSpeedU = 0.0f;
        float uvScrollSpeedV = 0.0f;
    };

    class VFXRibbonPreviewPipeline
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        core::OffscreenResources& offscreenResources;

        bool initialized = false;

        std::shared_ptr<core::Shader> ribbonShader;

        vk::Pipeline graphicsPipeline;
        vk::Pipeline multiplyPipeline; // VK-1472: Multiply blend variant (shares pipelineLayout)
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;

        vk::Buffer quadVertexBuffer;
        core::VulkanAllocation quadVertexBufferAllocation;
        vk::Buffer quadIndexBuffer;
        core::VulkanAllocation quadIndexBufferAllocation;

        // VK-1906: one set, camera buffer and instance buffer per swapchain image. updateCameraUBO only remembers the
        // camera; recording an image copies it, because the frame of another image may still be running on the GPU.
        std::vector<vk::DescriptorSet> descriptorSets;
        common::PerImageBuffer cameraBuffers;
        common::PerImageInstanceBuffers<VFXRibbonSegmentData> instanceBuffers{1024};
        VFXCameraUBO camera{};
        uint32_t currentInstanceCount = 0;

        vk::Image defaultTextureImage;
        core::VulkanAllocation defaultTextureAllocation;
        vk::ImageView defaultTextureImageView;
        vk::Sampler textureSampler;

        std::unique_ptr<core::Texture> customTexture;
        std::string currentTexturePath;

        VFXRibbonPreviewPushConstants pushConstants;

    public:
        explicit VFXRibbonPreviewPipeline(core::Device& device, core::SwapChain& swapChain,
                                           core::OffscreenResources& offscreenResources);
        ~VFXRibbonPreviewPipeline();

        void init();
        void recreate();
        void cleanUp();

        void updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                             const glm::vec3& cameraPos, float time);

        // For the image that is recorded next, after the wait for its previous frame.
        void setRibbonSegments(uint32_t imageIndex, const std::vector<VFXRibbonSegmentData>& segments);

        void setTexture(const std::string& texturePath);
        // VK-1900: the file was rewritten in place. The caller has waited for the device.
        bool usesTexture(const std::string& path) const;
        bool reloadTexture(core::TextureReloadSource& source);
        void setRenderingConfig(float alphaClipThreshold, ::vfx::VFXBlendMode blendMode,
                                float ribbonWidth,
                                const glm::vec3& glowColor = glm::vec3(1.0f),
                                float emissiveIntensity = 1.0f,
                                float uvScrollSpeedU = 0.0f, float uvScrollSpeedV = 0.0f);

        void recordCommandBuffer(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        // Bind+draw only (no render-pass begin/end) for VK-1451 composited preview.
        void recordDraws(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        bool isInitialized() const { return initialized; }

    private:
        void loadShader();
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void createDescriptorSets();
        void createPipeline();
        void createBuffers();
        void createDefaultTexture();
        void createSampler();

        // Rewrites the set of every image: only while the GPU is idle.
        void updateDescriptorSets();
    };
}
