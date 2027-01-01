#pragma once
#include "../core/GraphicsConstants.hpp"
#include "../core/OffScreen.hpp"
#include "../core/VulkanMemoryManager.hpp"
#include "postprocess/effects/ToneMappingEffect.hpp"
#include <rendertexture/RenderTextureTypes.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <vector>

namespace core
{
    class Device;
    class SwapChain;
    class CommandPool;
}

namespace render
{
    class RenderPassHandler;

    namespace gpudriven
    {
        class GPUDrivenRenderer;
        class GPUDrivenCameraBuffer;
    }

    class RenderTextureViewPort
    {
    private:
        // One image is shown while the next one is drawn. The texture is not presented, so the swapchain's image count
        // does not matter.
        static constexpr uint32_t IMAGE_COUNT = core::MAX_FRAMES_IN_FLIGHT;
        static_assert(IMAGE_COUNT >= 2);

        core::Device& device;
        core::SwapChain& swapChain;
        std::unique_ptr<core::CommandPool> commandPool;

        vk::Sampler sampler;
        core::OffscreenResources offscreenResources;
        std::vector<core::DepthImage> depthImages;
        std::vector<vk::Fence> inFlightFences;
        std::vector<vk::Semaphore> renderCompleteSemaphores;

        uint32_t width = 512;
        uint32_t height = 512;
        glm::vec4 clearColor{0.0f, 0.0f, 0.0f, 1.0f};
        bool renderShadows = false; // false = skip shadow sampling (flat-lit, e.g. minimap)
        bool tonemap = true; // VK-1419: true = tonemap/gamma to match main viewport; false = raw HDR
        bool signalsRenderComplete = true;
        uint32_t lastRenderedImageIndex = 0;
        vk::Semaphore lastRenderCompleteSemaphore{};
        bool lastRenderSubmitted = false;
        bool initialized = false;

        // VK-1334: per-RTT camera resources. Lazily allocated on the first render() call once
        // the main mesh / cull pipelines are reachable through `mainPassHandler`. RTT recording
        // writes only into these buffers and binds only these descriptor sets, so the shared
        // main-camera buffers are never CPU-mutated mid-flight.
        bool perRTTResourcesInitialized = false;

        // Per-image static-mesh CameraUBO (binds at set 0 / binding 0 of the IBL descriptor set).
        std::vector<vk::Buffer> rttMeshCameraUBOs;
        std::vector<core::VulkanAllocation> rttMeshCameraUBOAllocs;
        vk::DescriptorPool rttMeshIBLDescPool;
        std::vector<vk::DescriptorSet> rttMeshIBLDescSets;
        uint64_t rttIBLDescriptorVersion = 0;

        // Per-image skybox CameraUBO. The shared IBL skybox UBO belongs to the main viewport;
        // RTT submits may execute later, so they must not depend on that mutable buffer.
        std::vector<vk::Buffer> rttSkyboxCameraUBOs;
        std::vector<core::VulkanAllocation> rttSkyboxCameraUBOAllocs;
        vk::DescriptorPool rttSkyboxDescPool;
        std::vector<vk::DescriptorSet> rttSkyboxDescSets;

        // Per-image GPU-driven cull camera buffer (binds at set 0 / binding 1 of the cull set).
        std::vector<std::unique_ptr<gpudriven::GPUDrivenCameraBuffer>> rttGPUDrivenCameraBuffers;
        vk::DescriptorPool rttCullDescPool;
        std::vector<vk::DescriptorSet> rttCullDescSets;

        gpudriven::GPUDrivenRenderer* rttCullDescPoolOwnerRenderer = nullptr;

        // VK-1419: optional tonemap pass so a render texture showing the lit scene matches the main
        // viewport instead of sampling raw clipped HDR. Lazily allocated in createOffscreenResources()
        // only when `tonemap` is true; torn down in cleanupOffscreenResources().
        // The pass reads the HDR colorImages[i], writes a scratch image of its own, then
        // copies the scratch back into colorImages[i], so downstream consumers keep sampling colorImages.
        std::unique_ptr<render::postprocess::ToneMappingEffect> tonemapEffect;
        std::vector<core::ColorImage> tonemapScratchImages;
        vk::DescriptorPool tonemapInputDescPool{};
        std::vector<vk::DescriptorSet> tonemapInputDescSets;

    public:
        RenderTextureViewPort(core::Device& device, core::SwapChain& swapChain);
        ~RenderTextureViewPort();

        RenderTextureViewPort(const RenderTextureViewPort&) = delete;
        RenderTextureViewPort& operator=(const RenderTextureViewPort&) = delete;

        // Another size is another viewport. After a throw cleanUp() frees what is there.
        void init(uint32_t width, uint32_t height);
        void cleanUp();

        void setClearColor(const glm::vec4& color) { clearColor = color; }
        void setRenderShadows(bool value) { renderShadows = value; }
        void setTonemap(bool value) { tonemap = value; }
        // VK-1905: false for a view whose semaphore nobody waits for: a binary semaphore must not be signalled again
        // before a wait.
        void setSignalsRenderComplete(bool value) { signalsRenderComplete = value; }

        // Render scene from RTT camera perspective using the shared main renderer.
        // time: the main camera's for a render texture. A reflection probe keeps 0, so that its bake is repeatable.
        vk::DescriptorSet render(
            RenderPassHandler* mainPassHandler,
            const glm::mat4& view,
            const glm::mat4& projection,
            const glm::vec3& cameraPosition,
            float nearPlane,
            float farPlane,
            uint32_t cullingMask = 0xFFFFFFFFu,
            float time = 0.0f
        );

        uint32_t getWidth() const { return width; }
        uint32_t getHeight() const { return height; }
        bool isInitialized() const { return initialized; }

        vk::ImageView getLastRenderedImageView() const;
        vk::Image getLastRenderedImage() const;
        uint32_t getLastRenderedImageIndex() const { return lastRenderedImageIndex; }
        vk::ImageView getImageView(uint32_t imageIndex) const;
        vk::Sampler getTextureSampler() const { return sampler; }
        vk::Semaphore getLastRenderCompleteSemaphore() const { return lastRenderCompleteSemaphore; }
        bool didSubmitLastRender() const { return lastRenderSubmitted; }

        // VK-1334 minimap flicker fix: returns the view for the slot most recently rendered.
        // Cold slots are pre-cleared to clearColor when they are made, so this is always a
        // safe-to-sample image even before any render() call.
        vk::ImageView getLatestImageView() const { return getImageView(lastRenderedImageIndex); }

    private:
        void createOffscreenResources();
        void cleanupOffscreenResources();
        void createSampler();
        void updateDescriptorSets(vk::DescriptorSet& descriptorSet, const vk::ImageView& imageView) const;

        // VK-1334
        void ensurePerRTTResources(RenderPassHandler* mainPassHandler);
        void ensurePerRTTDescriptorResources(RenderPassHandler* mainPassHandler);
        void cleanupPerRTTDescriptorResources();
        void cleanupPerRTTResources();
    };
}
