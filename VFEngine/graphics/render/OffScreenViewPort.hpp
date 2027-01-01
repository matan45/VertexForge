#pragma once
#include "../core/OffScreen.hpp"
#include "../core/BlitSource.hpp"
#include "ViewportReadback.hpp"
#include "terrain/TerrainHitResult.hpp"
#include <glm/glm.hpp>
#include <vector>
#include <memory>
#include <functional>
#include <mutex>

namespace core
{
    class Device;
    class SwapChain;
    class CommandPool;
    class AsyncComputeManager;
}

namespace types
{
    struct DynamicResolutionSettings; // VK-1531
}

namespace render
{
    class RenderPassHandler;

    using PreRenderCallback = std::function<void()>;

    class OffScreenViewPort
    {
    public:
        struct PendingRenderWait
        {
            vk::Semaphore semaphore{};
            vk::PipelineStageFlags stageMask{vk::PipelineStageFlagBits::eFragmentShader};
            uint64_t timelineValue = 0;
        };

    private:
        core::Device& device;
        core::SwapChain& swapChain;
        std::unique_ptr<core::CommandPool> commandPool;
        std::unique_ptr<core::CommandPool> tailCommandPool; // VK-1905: the passes after the scene part

        std::unique_ptr<render::RenderPassHandler> renderPassHandler;

        vk::Sampler sampler;
        core::OffscreenResources offscreenResources;
        vk::DescriptorSet renderedTexture; // ImGui texture of the last rendered frame, null once recreate() freed it
        std::vector<vk::Fence> inFlightFences;

        // Async compute (non-owning, set by controller)
        core::AsyncComputeManager* asyncComputeManager = nullptr;
        uint32_t skipAsyncComputeFrames = 0;
        bool upscaleResourcesDirty = false;

        // VK-1531 dynamic-resolution controller state (owned here; ticked in render()).
        bool drEnabled = false;
        float drTargetMs = 16.6f;
        float drMinScale = 0.5f;
        float drAppliedScale = 1.0f;
        uint32_t drFramesOver = 0;
        uint32_t drFramesUnder = 0;

        // VK-1651: one-shot CPU copy of the final viewport image (MCP screenshot).
        ViewportReadback viewportReadback;

        inline static std::mutex pendingRenderWaitsMutex;
        inline static std::vector<PendingRenderWait> pendingRenderWaits;

    public:
        explicit OffScreenViewPort(core::Device& device, core::SwapChain& swapChain);
        ~OffScreenViewPort();

        void init();
        void recreate();
        vk::DescriptorSet render(const PreRenderCallback& preRenderCallback = nullptr);
        vk::DescriptorSet getRenderedTexture() const { return renderedTexture; }

        void cleanUp();
        render::RenderPassHandler* getRenderPassHandler() const { return renderPassHandler.get(); }

        // VK-1673: the image render() presents for a swapchain image, and its size, in
        // eShaderReadOnlyOptimal once render() ran for that index (runtime blit).
        core::BlitSource getPresentImage(uint32_t index) const;

        void setRaycastCursorUV(const glm::vec2& uv);
        void clearRaycastCursor();
        terrain::TerrainHitResult getTerrainHitResult() const;

        void setBrushOverlayParams(float radius, float falloff, float shape, float stampRotation = 0.0f);
        void setStampOverlay(vk::Buffer buffer, uint32_t width, uint32_t height, float rotation);
        void clearStampOverlay();
        void setAsyncComputeManager(core::AsyncComputeManager* manager);

        const core::OffscreenResources& getOffscreenResources() const { return offscreenResources; }
        core::OffscreenResources& getOffscreenResources() { return offscreenResources; }

        void setUpscaleResourcesDirty(bool dirty) { upscaleResourcesDirty = dirty; }
        bool isUpscaleResourcesDirty() const { return upscaleResourcesDirty; }

        // VK-1531 adaptive dynamic resolution. The controller is ticked once per frame from
        // render(); the settings ride the RenderSettings apply path. A scale step reallocates the
        // offscreen targets in place and blanks ImGui for one frame (RenderManager one-frame skip,
        // the same contract as a window resize).
        void setDynamicResolutionSettings(const types::DynamicResolutionSettings& s);

        // VK-1651: thread-safe (main thread). The copy is recorded by render() once the
        // request has settled and completes when that frame's fence is next waited.
        uint64_t requestViewportReadback(uint32_t settleFrames) { return viewportReadback.request(settleFrames); }
        services::ViewportReadbackResult takeViewportReadback(uint64_t ticket) { return viewportReadback.take(ticket); }

        static void addPendingRenderWait(PendingRenderWait wait);

    private:
        // Returns the command buffer that still records (the tail when the frame was split).
        vk::CommandBuffer draw(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        // The display-resolution composite is presented (upscaler active), not the scene color.
        bool presentsDisplayImage() const;
        void tickDynamicResolution();
        static std::vector<PendingRenderWait> consumePendingRenderWaits();

        void createOffscreenResources();
        void cleanupOffscreenResources();
        void createUpscaleResources(uint32_t renderWidth, uint32_t renderHeight,
                                     uint32_t displayWidth, uint32_t displayHeight);
        void cleanupUpscaleResources();
        void createPrevFrameDepthResources(uint32_t width, uint32_t height);
        void cleanupPrevFrameDepthResources();
        void updateDescriptorSets(vk::DescriptorSet& descriptorSet, const vk::ImageView& imageView) const;
        void createSampler();
    };
}
