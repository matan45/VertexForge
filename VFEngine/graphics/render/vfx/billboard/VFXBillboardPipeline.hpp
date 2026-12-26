#pragma once

#include "VFXBillboardTypes.hpp"
#include "vfx/VFXBlendMode.hpp"
#include "../compute/GPUVFXTypes.hpp"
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
    class VFXBillboardPipeline
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        core::OffscreenResources& offscreenResources;

        bool initialized = false;

        std::shared_ptr<core::Shader> vfxShader;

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
        common::PerImageInstanceBuffers<VFXInstanceData> instanceBuffers{1024};
        VFXCameraUBO camera{};
        uint32_t currentInstanceCount = 0;

        vk::Image defaultTextureImage;
        core::VulkanAllocation defaultTextureAllocation;
        vk::ImageView defaultTextureImageView;
        vk::Sampler textureSampler;

        std::unique_ptr<core::Texture> customTexture;
        std::string currentTexturePath;

        VFXFlipbookPushConstants flipbookPC{1.0f, 1.0f, 0.1f, 0, RenderModeFlags::Billboard, 1.0f};

    public:
        explicit VFXBillboardPipeline(core::Device& device, core::SwapChain& swapChain,
                                      core::OffscreenResources& offscreenResources);
        ~VFXBillboardPipeline();

        void init();
        void recreate();
        void cleanUp();

        void updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                             const glm::vec3& cameraPos, float time);

        // For the image that is recorded next, after the wait for its previous frame.
        void setParticleInstances(uint32_t imageIndex, const std::vector<VFXInstanceData>& instances);

        void setTexture(const std::string& texturePath);
        // VK-1900: the file was rewritten in place. The caller has waited for the device.
        bool usesTexture(const std::string& path) const;
        bool reloadTexture(core::TextureReloadSource& source);

        void setFlipbookConfig(const VFXFlipbookConfig& config);

        void recordCommandBuffer(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        // Record only the bind+draw commands (no render-pass begin/end). Lets a caller
        // composite several emitters into one already-open dynamic-rendering pass
        // (VK-1451 sequence preview). recordCommandBuffer = begin + recordDraws + end.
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
