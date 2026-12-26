#include "OffScreenViewPort.hpp"
#include "../core/Device.hpp"
#include "../core/SwapChain.hpp"
#include "../core/CommandPool.hpp"
#include "../core/ImageUtilities.hpp"
#include "../core/Utilities.hpp"
#include "../core/RenderManager.hpp"
#include "../core/AsyncComputeManager.hpp"
#include "../render/RenderPassHandler.hpp"
#include "upscaling/UpscaleManager.hpp"
#include "upscaling/DynamicResolutionBudget.hpp"
#include "types/CameraTypes.hpp"
#include "types/RenderSettings.hpp"
#include "stats/GpuPassStats.hpp"
#include "print/Log.hpp"
#include <array>
#include <imgui.h>
#include <imgui_impl_vulkan.h>

namespace render
{
    void OffScreenViewPort::addPendingRenderWait(PendingRenderWait wait)
    {
        if (!wait.semaphore)
            return;

        std::lock_guard lock(pendingRenderWaitsMutex);
        pendingRenderWaits.push_back(wait);
    }

    std::vector<OffScreenViewPort::PendingRenderWait> OffScreenViewPort::consumePendingRenderWaits()
    {
        std::lock_guard lock(pendingRenderWaitsMutex);
        std::vector<PendingRenderWait> waits;
        waits.swap(pendingRenderWaits);
        return waits;
    }

    OffScreenViewPort::OffScreenViewPort(core::Device& device, core::SwapChain& swapChain) : device{device}
        , swapChain{swapChain}
        , commandPool{std::make_unique<core::CommandPool>(device, swapChain)}
        , tailCommandPool{std::make_unique<core::CommandPool>(device, swapChain)}
        , viewportReadback{device}
    {
    }

    OffScreenViewPort::~OffScreenViewPort()
    {
        if (commandPool)
        {
            commandPool->cleanUp();
        }
        if (tailCommandPool)
        {
            tailCommandPool->cleanUp();
        }
    }

    void OffScreenViewPort::init()
    {
        createSampler();
        createOffscreenResources();

        // One fence per frame-in-flight slot (not per swapchain image): the
        // per-frame resources this fence guards (secondary command buffers in
        // ThreadCommandPoolManager, etc.) are keyed by imageIndex % MAX_FRAMES_IN_FLIGHT
        vk::FenceCreateInfo fenceInfo{vk::FenceCreateFlagBits::eSignaled};
        inFlightFences.resize(core::MAX_FRAMES_IN_FLIGHT);
        for (auto& fence : inFlightFences)
        {
            fence = device.getLogicalDevice().createFence(fenceInfo);
        }

        renderPassHandler = std::make_unique<render::RenderPassHandler>(device, swapChain, offscreenResources);
        renderPassHandler->init();

        if (auto* dq = core::RenderManager::getGlobalDeletionQueue())
            renderPassHandler->setDeletionQueue(dq);

        renderPassHandler->initHiZ(types::MAIN_CAMERA_ID,
                                   offscreenResources.depthImage.depthImage,
                                   offscreenResources.depthImage.depthImageView,
                                   swapChain.getSwapchainDepthStencilFormat());

        viewportReadback.setAvailable(true);
    }

    vk::DescriptorSet OffScreenViewPort::render(const PreRenderCallback& preRenderCallback)
    {
        uint32_t imageIndex = core::RenderManager::getImageIndex();
        uint32_t currentFrame = imageIndex % core::MAX_FRAMES_IN_FLIGHT;

        // Fences are keyed by frame-in-flight slot, so this single wait covers the
        // previous submission that used this slot's resources (secondary command
        // buffers etc.) — and, by queue submission order, every earlier offscreen
        // submission too (including the last render to this swapchain image).
        vk::Result result = device.getLogicalDevice().waitForFences(
            1, &inFlightFences[currentFrame], VK_TRUE, UINT64_MAX);

        result = device.getLogicalDevice().resetFences(1, &inFlightFences[currentFrame]);
        (void)result;

        // VK-1651: a viewport readback recorded in this slot is complete now that its fence
        // has been waited — move the pixels to the CPU before the slot is reused.
        viewportReadback.onFenceWaited(currentFrame);

        // VK-1813: the culling counters the main view copied in this slot are complete too.
        if (renderPassHandler)
            renderPassHandler->onCullingStatsFenceWaited(currentFrame);

        // VK-1531: run the adaptive dynamic-resolution controller here — after this frame-in-flight
        // slot's fence is signaled (so its GPU work is done and recreate()'s waitIdle is safe) and
        // BEFORE any command recording below. A scale step reallocates the offscreen targets in
        // place; hysteresis keeps steps 10-30 frames apart, so the cost is amortized.
        tickDynamicResolution();

        // VK-1502: lazily create last-frame depth copies when a VFX emitter enables depth-buffer collision
        // (so the DepthCopy pass runs and the sim can sample last-frame depth). Idempotent; created here —
        // before this frame's graph is built and before the async-compute record — so DepthCopy is included
        // this frame. Zero cost when no emitter enables it. Teardown/resize destroys it; this recreates it.
        if (!offscreenResources.prevFrameDepthCreated && renderPassHandler && renderPassHandler->vfxNeedsPrevFrameDepth())
        {
            vk::Extent2D renderExtent = swapChain.getSwapchainExtent();
            createPrevFrameDepthResources(renderExtent.width, renderExtent.height);
        }

        // VK-1502: feed the VFX sim the last-frame depth views + active slot BEFORE both the async-compute
        // record (below) and the sync draw (which both dispatch the sim this frame).
        if (renderPassHandler)
            renderPassHandler->updateVFXPrevFrameDepth();

        // Read back previous frame's results and update brush overlay BEFORE rendering
        // so the overlay position matches the current raycast hit in this frame's render
        renderPassHandler->readBackLightOcclusionResults();
        renderPassHandler->readBackTerrainRaycastResults();
        renderPassHandler->updateBrushOverlayFromHitResult();

        if (preRenderCallback)
        {
            preRenderCallback();
        }

        auto pendingWaits = consumePendingRenderWaits();

        // VK-1905: a probe face is submitted before the async compute work, whose light buffers it uses too.
        const bool probeSubmitted = renderPassHandler->tickReflectionProbes();

        if (skipAsyncComputeFrames > 0)
        {
            skipAsyncComputeFrames--;
        }

        // The scene part signals in a frame without async compute too: the next async work waits for it.
        const bool sceneSignals = asyncComputeManager && asyncComputeManager->isEnabled();
        bool useAsyncCompute = sceneSignals && renderPassHandler && skipAsyncComputeFrames == 0;

        // Set async compute state on render pass handler
        if (renderPassHandler)
        {
            renderPassHandler->setAsyncComputeActive(useAsyncCompute);
        }

        if (useAsyncCompute)
        {
            // The render textures and the probe face read what the async compute work overwrites.
            if (probeSubmitted || !pendingWaits.empty())
                asyncComputeManager->signalAfterEarlierViews();

            vk::CommandBuffer asyncCmd = asyncComputeManager->beginFrame(currentFrame);
            renderPassHandler->recordAsyncCompute(asyncCmd);
            asyncComputeManager->submitComputeWork(currentFrame);
        }

        const vk::CommandBuffer sceneBuffer = commandPool->getCommandBuffer(imageIndex);
        vk::CommandBuffer commandBuffer = sceneBuffer;
        commandBuffer.reset();

        commandBuffer.begin(vk::CommandBufferBeginInfo{});

        // VK-1905: the passes after the scene part go into a second command buffer, so that the next frame's async
        // compute work waits for the scene part only.
        if (sceneSignals)
        {
            renderPassHandler->setSceneEndCallback([this, imageIndex](vk::CommandBuffer scene) {
                scene.end();
                const vk::CommandBuffer tail = tailCommandPool->getCommandBuffer(imageIndex);
                tail.reset();
                tail.begin(vk::CommandBufferBeginInfo{});
                return tail;
            });
        }
        else
        {
            renderPassHandler->setSceneEndCallback({});
        }

        commandBuffer = draw(commandBuffer, imageIndex);

        // The image presented this frame (editor viewport, runtime blit): the display-resolution
        // composite when the upscaler is active, else the render-resolution scene color.
        const bool presentDisplayImage = presentsDisplayImage();

        // VK-1651: record a pending viewport readback of exactly that image. End-of-frame
        // layouts: the render graph leaves the scene color in eColorAttachmentOptimal (UIOverlays
        // is always its last image write and the graph adds no final transition); the post-upscale
        // path and the UI composite leave the display images in eShaderReadOnlyOptimal.
        if (presentDisplayImage)
        {
            viewportReadback.recordIfArmed(commandBuffer,
                                           offscreenResources.displayColorImages[imageIndex].colorImage,
                                           vk::ImageLayout::eShaderReadOnlyOptimal,
                                           swapChain.getDisplayExtent(), currentFrame);
        }
        else
        {
            viewportReadback.recordIfArmed(commandBuffer,
                                           offscreenResources.colorImages[imageIndex].colorImage,
                                           vk::ImageLayout::eColorAttachmentOptimal,
                                           swapChain.getSwapchainExtent(), currentFrame);

            // VK-1673: both presenters (ImGui's viewport image, the Runtime's blit) read the scene color in
            // eShaderReadOnlyOptimal, like the display images. The next frame's graph imports it as eUndefined.
            vk::ImageMemoryBarrier2 toPresented{};
            toPresented.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
            toPresented.srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite;
            toPresented.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader;
            toPresented.dstAccessMask = vk::AccessFlagBits2::eShaderRead;
            toPresented.oldLayout = vk::ImageLayout::eColorAttachmentOptimal;
            toPresented.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            toPresented.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toPresented.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toPresented.image = offscreenResources.colorImages[imageIndex].colorImage;
            toPresented.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

            vk::DependencyInfo dependency{};
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &toPresented;
            commandBuffer.pipelineBarrier2KHR(dependency);
        }

        commandBuffer.end();

        std::vector<vk::Semaphore> waitSemaphores;
        std::vector<vk::PipelineStageFlags> waitStages;
        std::vector<uint64_t> waitValues;
        waitSemaphores.reserve(1 + pendingWaits.size());
        waitStages.reserve(1 + pendingWaits.size());
        waitValues.reserve(1 + pendingWaits.size());

        if (useAsyncCompute)
        {
            // Everything that reads the async compute results waits for them. The VFX simulation also writes the draw
            // commands and the particles, which the VFX draws read before fragment shading.
            waitSemaphores.push_back(asyncComputeManager->getComputeTimelineSemaphore());
            waitStages.push_back(vk::PipelineStageFlagBits::eDrawIndirect |
                                 vk::PipelineStageFlagBits::eVertexShader |
                                 vk::PipelineStageFlagBits::eFragmentShader |
                                 vk::PipelineStageFlagBits::eComputeShader |
                                 vk::PipelineStageFlagBits::eTaskShaderEXT);
            waitValues.push_back(asyncComputeManager->getComputeWaitValue());
        }

        for (const auto& wait : pendingWaits)
        {
            waitSemaphores.push_back(wait.semaphore);
            waitStages.push_back(wait.stageMask);
            waitValues.push_back(wait.timelineValue);
        }

        // Batch 0 holds the scene part, or the whole frame when nothing split it. Its waits also hold back batch 1,
        // which comes later in submission order.
        std::array<vk::SubmitInfo, 2> batches{};
        batches[0].waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
        batches[0].pWaitSemaphores = waitSemaphores.data();
        batches[0].pWaitDstStageMask = waitStages.data();
        batches[0].commandBufferCount = 1;
        batches[0].pCommandBuffers = &sceneBuffer;

        vk::Semaphore sceneTimeline;
        uint64_t sceneValue = 0;
        vk::TimelineSemaphoreSubmitInfo timelineInfo{};
        if (sceneSignals)
        {
            sceneTimeline = asyncComputeManager->getGraphicsTimelineSemaphore();
            sceneValue = asyncComputeManager->getNextGraphicsValue();

            timelineInfo.waitSemaphoreValueCount = static_cast<uint32_t>(waitValues.size());
            timelineInfo.pWaitSemaphoreValues = waitValues.data();
            timelineInfo.signalSemaphoreValueCount = 1;
            timelineInfo.pSignalSemaphoreValues = &sceneValue;

            batches[0].pNext = &timelineInfo;
            batches[0].signalSemaphoreCount = 1;
            batches[0].pSignalSemaphores = &sceneTimeline;
        }

        batches[1].commandBufferCount = 1;
        batches[1].pCommandBuffers = &commandBuffer;

        const uint32_t batchCount = commandBuffer != sceneBuffer ? 2u : 1u;
        device.submitGraphics(vk::ArrayProxy<const vk::SubmitInfo>(batchCount, batches.data()),
                              inFlightFences[currentFrame]);
        if (sceneSignals)
            asyncComputeManager->onGraphicsSubmitted(sceneValue);

        // Fence-based sync: inFlightFences[currentFrame] is waited on at the top of render()
        // when this frame-in-flight slot comes around again. No need to stall the entire queue.

        if (presentDisplayImage)
            return offscreenResources.displayColorImages[imageIndex].descriptorSet;
        return offscreenResources.colorImages[imageIndex].descriptorSet;
    }

    void OffScreenViewPort::setAsyncComputeManager(core::AsyncComputeManager* manager)
    {
        asyncComputeManager = manager;
    }

    void OffScreenViewPort::cleanUp()
    {
        device.getLogicalDevice().waitIdle();

        viewportReadback.cleanUp();

        renderPassHandler->cleanUp();
        commandPool->cleanUp();
        tailCommandPool->cleanUp();

        for (auto& fence : inFlightFences)
        {
            if (fence)
            {
                device.getLogicalDevice().destroyFence(fence);
            }
        }
        inFlightFences.clear();

        if (ImGui::GetCurrentContext())
        {
            for (auto const& resources : offscreenResources.colorImages)
            {
                if (resources.descriptorSet)
                    ImGui_ImplVulkan_RemoveTexture(resources.descriptorSet);
            }
            for (auto const& resources : offscreenResources.displayColorImages)
            {
                if (resources.descriptorSet)
                    ImGui_ImplVulkan_RemoveTexture(resources.descriptorSet);
            }
        }

        device.getLogicalDevice().destroySampler(sampler);

        cleanupOffscreenResources();
    }

    void OffScreenViewPort::cleanupOffscreenResources()
    {
        for (auto const& resources : offscreenResources.colorImages)
        {
            device.getLogicalDevice().destroyImageView(resources.colorImageView);
            device.getLogicalDevice().destroyImage(resources.colorImage);
            device.getMemoryManager().free(resources.colorImageAllocation);
        }
        offscreenResources.colorImages.clear();

        // Scoped MSAA targets
        for (auto const& resources : offscreenResources.colorImagesMSAA)
        {
            device.getLogicalDevice().destroyImageView(resources.colorImageView);
            device.getLogicalDevice().destroyImage(resources.colorImage);
            device.getMemoryManager().free(resources.colorImageAllocation);
        }
        offscreenResources.colorImagesMSAA.clear();

        if (offscreenResources.depthImageMSAA.depthImageView)
        {
            device.getLogicalDevice().destroyImageView(offscreenResources.depthImageMSAA.depthImageView);
            offscreenResources.depthImageMSAA.depthImageView = nullptr;
        }
        if (offscreenResources.depthImageMSAA.depthImage)
        {
            device.getLogicalDevice().destroyImage(offscreenResources.depthImageMSAA.depthImage);
            offscreenResources.depthImageMSAA.depthImage = nullptr;
        }
        if (offscreenResources.depthImageMSAA.depthImageAllocation)
        {
            device.getMemoryManager().free(offscreenResources.depthImageMSAA.depthImageAllocation);
            offscreenResources.depthImageMSAA.depthImageAllocation = {};
        }

        for (auto const& resources : offscreenResources.displayColorImages)
        {
            device.getLogicalDevice().destroyImageView(resources.colorImageView);
            device.getLogicalDevice().destroyImage(resources.colorImage);
            device.getMemoryManager().free(resources.colorImageAllocation);
        }
        offscreenResources.displayColorImages.clear();

        if (offscreenResources.depthImage.depthImageView)
        {
            device.getLogicalDevice().destroyImageView(offscreenResources.depthImage.depthImageView);
            offscreenResources.depthImage.depthImageView = nullptr;
        }
        if (offscreenResources.depthImage.depthImage)
        {
            device.getLogicalDevice().destroyImage(offscreenResources.depthImage.depthImage);
            offscreenResources.depthImage.depthImage = nullptr;
        }
        if (offscreenResources.depthImage.depthImageAllocation)
        {
            device.getMemoryManager().free(offscreenResources.depthImage.depthImageAllocation);
            offscreenResources.depthImage.depthImageAllocation = {};
        }

        // Cleanup UI stencil image
        if (offscreenResources.uiStencilImage.stencilImageView)
        {
            device.getLogicalDevice().destroyImageView(offscreenResources.uiStencilImage.stencilImageView);
            offscreenResources.uiStencilImage.stencilImageView = nullptr;
        }
        if (offscreenResources.uiStencilImage.stencilImage)
        {
            device.getLogicalDevice().destroyImage(offscreenResources.uiStencilImage.stencilImage);
            offscreenResources.uiStencilImage.stencilImage = nullptr;
        }
        if (offscreenResources.uiStencilImage.stencilImageAllocation)
        {
            device.getMemoryManager().free(offscreenResources.uiStencilImage.stencilImageAllocation);
            offscreenResources.uiStencilImage.stencilImageAllocation = {};
        }

        cleanupUpscaleResources();

        // VK-1502/VK-1662: the last-frame depth copies belong to the VFX depth collision, not the upscaler, so every
        // offscreen teardown/resize releases them; render() recreates them lazily at the new size. Before, only
        // cleanupUpscaleResources released them, and with upscaling off it returns early - they leaked and kept their
        // old size across a resize. Idempotent: a no-op when cleanupUpscaleResources already released them.
        cleanupPrevFrameDepthResources();
    }

    void OffScreenViewPort::recreate()
    {
        if (asyncComputeManager)
        {
            asyncComputeManager->waitIdle();
        }

        device.getLogicalDevice().waitIdle();

        // VK-1905: they hold one command buffer per swapchain image, and the new swapchain may have more images.
        commandPool->recreate();
        tailCommandPool->recreate();

        // VK-1651: the device is idle, so a recorded readback has landed — finish it before the
        // images are reallocated. A request not yet recorded stays pending for the new targets.
        viewportReadback.onRecreate();

        if (ImGui::GetCurrentContext())
        {
            for (auto const& resources : offscreenResources.colorImages)
            {
                if (resources.descriptorSet)
                    ImGui_ImplVulkan_RemoveTexture(resources.descriptorSet);
            }
            for (auto const& resources : offscreenResources.displayColorImages)
            {
                if (resources.descriptorSet)
                    ImGui_ImplVulkan_RemoveTexture(resources.descriptorSet);
            }
            if (offscreenResources.upscaleOutput.descriptorSet)
            {
                ImGui_ImplVulkan_RemoveTexture(offscreenResources.upscaleOutput.descriptorSet);
                offscreenResources.upscaleOutput.descriptorSet = nullptr;
            }
        }

        // The display size may have changed (window resize), so the ResolutionManager always gets the new one and
        // the render extent is derived from it again.
        // VK-1531: the upscaler and dynamic resolution (also with the upscaler OFF) render below the display size,
        // at the size the ResolutionManager derives from the quality and the current dynamicScale.
        // VK-1821: with neither, the override is cleared. An override that dynamic resolution left behind kept the
        // scene at the size of the old window after every later resize.
        auto* upscaleManager = device.getUpscaleManager();
        if (upscaleManager)
        {
            auto& resMgr = upscaleManager->getResolutionManager();
            auto displayExtent = swapChain.getDisplayExtent();
            resMgr.setDisplayResolution(displayExtent.width, displayExtent.height);
            const bool splitsResolution = upscaleManager->isActive() || drEnabled;
            swapChain.setRenderExtentOverride(splitsResolution ? resMgr.getRenderResolution() : vk::Extent2D{0, 0});
        }

        cleanupOffscreenResources();
        createOffscreenResources();

        renderPassHandler->recreate();

        // VK-1808: every size change ends here (window resize, display settings, dynamic resolution, the
        // full post-process apply), and the ResolutionManager holds the new sizes. Streamline keeps the DLSS
        // output size and the Frame Generation sizes it was last given, so hand it the new ones: only what
        // changed is sent. A new output size also restarts temporal accumulation, as the dynamic-resolution
        // and post-process paths do after their recreate.
        if (upscaleManager && upscaleManager->refreshSizeDependentOptions(swapChain.getImageCount()))
            renderPassHandler->resetUpscaleFirstFrame();

        skipAsyncComputeFrames = core::MAX_FRAMES_IN_FLIGHT;
    }

    core::BlitSource OffScreenViewPort::getPresentImage(uint32_t index) const
    {
        const bool display = presentsDisplayImage();
        const auto& images = display ? offscreenResources.displayColorImages : offscreenResources.colorImages;
        if (index >= images.size())
            return {};

        const vk::Extent2D extent = display ? swapChain.getDisplayExtent() : swapChain.getSwapchainExtent();
        return {static_cast<VkImage>(images[index].colorImage), extent.width, extent.height};
    }

    bool OffScreenViewPort::presentsDisplayImage() const
    {
        const auto* upscaleManager = device.getUpscaleManager();
        return upscaleManager && upscaleManager->isActive() && !offscreenResources.displayColorImages.empty();
    }

    void OffScreenViewPort::setDynamicResolutionSettings(const types::DynamicResolutionSettings& s)
    {
        drEnabled = s.enabled;
        drTargetMs = s.gpuFrameTimeTargetMs;
        drMinScale = s.minScale;
    }

    void OffScreenViewPort::tickDynamicResolution()
    {
        // Internal tunables (mirror RTShadowProfiler's constants). Deliberately asymmetric:
        // react quickly when over budget, creep back slowly to damp oscillation.
        constexpr uint32_t kHysteresisFramesDown = 10;
        constexpr uint32_t kHysteresisFramesUp = 30;
        constexpr float kRestoreThreshold = 0.7f;
        constexpr float kDownStep = 0.10f;
        constexpr float kUpStep = 0.05f;

        auto* upscaleManager = device.getUpscaleManager();
        if (!upscaleManager) return;
        auto& resMgr = upscaleManager->getResolutionManager();

        float desiredScale = drAppliedScale;

        if (drEnabled)
        {
            auto& stats = GpuPassStats::instance();

            upscaling::DynResInputs in{};
            in.enabled = true;
            in.haveFrameTime = stats.hasFrameGpuTime();
            in.emaFrameGpuMs = stats.emaFrameGpuMs();
            in.targetMs = drTargetMs;
            in.restoreThreshold = kRestoreThreshold;
            in.framesOverBudget = drFramesOver;
            in.framesUnderBudget = drFramesUnder;
            in.hysteresisFramesDown = kHysteresisFramesDown;
            in.hysteresisFramesUp = kHysteresisFramesUp;
            in.appliedScale = drAppliedScale;
            in.minScale = drMinScale;
            in.maxScale = 1.0f;
            in.downStep = kDownStep;
            in.upStep = kUpStep;

            // The EMA-vs-target comparison and the deadband counter maintenance now live inside the
            // unit-tested core; the tick only carries the counters + applied scale across frames.
            const upscaling::DynResDecision d = upscaling::evaluateDynamicResolutionCore(in);
            drFramesOver = d.framesOverBudget;
            drFramesUnder = d.framesUnderBudget;
            if (d.newScale.has_value())
                desiredScale = d.newScale.value();
        }
        else
        {
            // Disabled: release any active downscale so the viewport returns to native.
            drFramesOver = 0;
            drFramesUnder = 0;
            if (drAppliedScale < 1.0f)
                desiredScale = 1.0f;
        }

        if (desiredScale == drAppliedScale)
            return;

        // Route through the ResolutionManager (the single source of truth that recreate() and the
        // resize path re-read), then only pay the waitIdle + realloc when the even pixel extent
        // actually changes — near the clamp bounds the scale can move without changing pixels.
        auto displayExtent = swapChain.getDisplayExtent();
        resMgr.setDisplayResolution(displayExtent.width, displayExtent.height);
        const vk::Extent2D before = resMgr.getRenderResolution();
        resMgr.setDynamicScale(desiredScale, drEnabled ? drMinScale : 0.05f);
        const vk::Extent2D after = resMgr.getRenderResolution();
        drAppliedScale = desiredScale;

        if (after.width == before.width && after.height == before.height)
            return;

        // recreate() derives the override again from the ResolutionManager (VK-1821: it clears it once dynamic
        // resolution is off and no upscaler runs, which is the same native size), then reallocates. It
        // waitIdle()s internally.
        swapChain.setRenderExtentOverride(after);
        recreate();

        setUpscaleResourcesDirty(true);
        if (renderPassHandler)
            renderPassHandler->resetUpscaleFirstFrame();

        // recreate() freed the offscreen ImGui viewport descriptors; the editor's already-snapshotted
        // draw data for this frame still references the old set, so skip one ImGui frame (same
        // contract as a window resize). No-op in the runtime blit present path.
        core::RenderManager::requestSkipImguiNextFrame();
    }

    vk::CommandBuffer OffScreenViewPort::draw(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
    {
        return renderPassHandler->draw(commandBuffer, imageIndex);
    }

    void OffScreenViewPort::createOffscreenResources()
    {
        vk::Format colorFormat = swapChain.getSceneColorFormat();
        vk::Format depthFormat = swapChain.getSwapchainDepthStencilFormat();

        uint32_t renderWidth = swapChain.getSwapchainExtent().width;
        uint32_t renderHeight = swapChain.getSwapchainExtent().height;
        uint32_t displayWidth = swapChain.getDisplayExtent().width;
        uint32_t displayHeight = swapChain.getDisplayExtent().height;

        auto* upscaleManager = device.getUpscaleManager();
        bool upscaling = upscaleManager && upscaleManager->isActive();

        // Scoped MSAA: the upscaler (DLSS/DLAA) and MSAA are mutually exclusive AA
        // paths, so MSAA is disabled whenever the temporal upscaler is active.
        offscreenResources.sampleCount = upscaling ? vk::SampleCountFlagBits::e1 : swapChain.getMSAASamples();
        const vk::SampleCountFlagBits msaaSamples = offscreenResources.sampleCount;
        const bool msaa = offscreenResources.msaaEnabled();

        core::ImageInfoRequest imageColorInfo(device.getLogicalDevice(), device.getPhysicalDevice());
        imageColorInfo.width = renderWidth;
        imageColorInfo.height = renderHeight;
        imageColorInfo.format = colorFormat;
        imageColorInfo.tiling = vk::ImageTiling::eOptimal;
        imageColorInfo.usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
        imageColorInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::ImageInfoRequest imageDepthInfo(device.getLogicalDevice(), device.getPhysicalDevice());
        imageDepthInfo.width = renderWidth;
        imageDepthInfo.height = renderHeight;
        imageDepthInfo.format = depthFormat;
        imageDepthInfo.tiling = vk::ImageTiling::eOptimal;
        imageDepthInfo.usage = vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc;
        imageDepthInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::DepthImage depth;
        core::ImageUtilities::createImage(imageDepthInfo, depth.depthImage, depth.depthImageAllocation, device.getMemoryManager());
        core::ImageViewInfoRequest imageDepthRequest(device.getLogicalDevice(), depth.depthImage);

        imageDepthRequest.format = depthFormat;
        imageDepthRequest.aspectFlags = vk::ImageAspectFlagBits::eDepth;
        core::ImageUtilities::createImageView(imageDepthRequest, depth.depthImageView);

        vk::UniqueCommandBuffer trasitionDepthImage = core::Utilities::beginSingleTimeCommands(
            device.getLogicalDevice(), commandPool->getCommandPool());
        core::ImageUtilities::transitionImageLayout(trasitionDepthImage.get(), depth.depthImage, vk::ImageLayout::eUndefined,
                                               vk::ImageLayout::eDepthStencilAttachmentOptimal,
                                               vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil);
        core::Utilities::endSingleTimeCommands(device, trasitionDepthImage);

        offscreenResources.depthImage = std::move(depth);

        // Create UI stencil image (eS8Uint, 1 byte per pixel) — always at display resolution
        {
            core::ImageInfoRequest stencilInfo(device.getLogicalDevice(), device.getPhysicalDevice());
            stencilInfo.width = displayWidth;
            stencilInfo.height = displayHeight;
            stencilInfo.format = vk::Format::eS8Uint;
            stencilInfo.tiling = vk::ImageTiling::eOptimal;
            stencilInfo.usage = vk::ImageUsageFlagBits::eDepthStencilAttachment;
            stencilInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

            core::StencilImage stencil;
            core::ImageUtilities::createImage(stencilInfo, stencil.stencilImage, stencil.stencilImageAllocation, device.getMemoryManager());

            core::ImageViewInfoRequest stencilViewRequest(device.getLogicalDevice(), stencil.stencilImage);
            stencilViewRequest.format = vk::Format::eS8Uint;
            stencilViewRequest.aspectFlags = vk::ImageAspectFlagBits::eStencil;
            core::ImageUtilities::createImageView(stencilViewRequest, stencil.stencilImageView);

            vk::UniqueCommandBuffer transitionStencilImage = core::Utilities::beginSingleTimeCommands(
                device.getLogicalDevice(), commandPool->getCommandPool());
            core::ImageUtilities::transitionImageLayout(transitionStencilImage.get(), stencil.stencilImage,
                                                   vk::ImageLayout::eUndefined,
                                                   vk::ImageLayout::eDepthStencilAttachmentOptimal,
                                                   vk::ImageAspectFlagBits::eStencil);
            core::Utilities::endSingleTimeCommands(device, transitionStencilImage);

            offscreenResources.uiStencilImage = std::move(stencil);
        }

        offscreenResources.colorImages.reserve(swapChain.getImageCount());

        for (size_t i = 0; i < swapChain.getImageCount(); i++)
        {
            core::ColorImage color;
            core::ImageUtilities::createImage(imageColorInfo, color.colorImage, color.colorImageAllocation, device.getMemoryManager());
            core::ImageViewInfoRequest imageColorViewRequest(device.getLogicalDevice(), color.colorImage);
            imageColorViewRequest.format = colorFormat;
            core::ImageUtilities::createImageView(imageColorViewRequest, color.colorImageView);

            vk::UniqueCommandBuffer trasitionColorImage = core::Utilities::beginSingleTimeCommands(
                device.getLogicalDevice(), commandPool->getCommandPool());
            core::ImageUtilities::transitionImageLayout(trasitionColorImage.get(), color.colorImage,
                                                   vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal,
                                                   vk::ImageAspectFlagBits::eColor);
            core::Utilities::endSingleTimeCommands(device, trasitionColorImage);

            updateDescriptorSets(color.descriptorSet, color.colorImageView);

            offscreenResources.colorImages.push_back(std::move(color));
        }

        // Scoped MSAA: multisampled color (per swapchain image) + depth that the
        // ClearColor/sky/opaque passes render into and resolve into the single-sample
        // colorImages/depthImage above. No eSampled — MSAA targets are attachment-only.
        if (msaa)
        {
            core::ImageInfoRequest msaaColorInfo(device.getLogicalDevice(), device.getPhysicalDevice());
            msaaColorInfo.width = renderWidth;
            msaaColorInfo.height = renderHeight;
            msaaColorInfo.format = colorFormat;
            msaaColorInfo.tiling = vk::ImageTiling::eOptimal;
            msaaColorInfo.usage = vk::ImageUsageFlagBits::eColorAttachment;
            msaaColorInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            msaaColorInfo.samples = msaaSamples;

            offscreenResources.colorImagesMSAA.reserve(swapChain.getImageCount());
            for (size_t i = 0; i < swapChain.getImageCount(); i++)
            {
                core::ColorImage color;
                core::ImageUtilities::createImage(msaaColorInfo, color.colorImage, color.colorImageAllocation, device.getMemoryManager());
                core::ImageViewInfoRequest viewReq(device.getLogicalDevice(), color.colorImage);
                viewReq.format = colorFormat;
                core::ImageUtilities::createImageView(viewReq, color.colorImageView);

                vk::UniqueCommandBuffer transitionCmd = core::Utilities::beginSingleTimeCommands(
                    device.getLogicalDevice(), commandPool->getCommandPool());
                core::ImageUtilities::transitionImageLayout(transitionCmd.get(), color.colorImage,
                    vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageAspectFlagBits::eColor);
                core::Utilities::endSingleTimeCommands(device, transitionCmd);

                offscreenResources.colorImagesMSAA.push_back(std::move(color));
            }

            core::ImageInfoRequest msaaDepthInfo(device.getLogicalDevice(), device.getPhysicalDevice());
            msaaDepthInfo.width = renderWidth;
            msaaDepthInfo.height = renderHeight;
            msaaDepthInfo.format = depthFormat;
            msaaDepthInfo.tiling = vk::ImageTiling::eOptimal;
            msaaDepthInfo.usage = vk::ImageUsageFlagBits::eDepthStencilAttachment;
            msaaDepthInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            msaaDepthInfo.samples = msaaSamples;

            core::DepthImage msaaDepth;
            core::ImageUtilities::createImage(msaaDepthInfo, msaaDepth.depthImage, msaaDepth.depthImageAllocation, device.getMemoryManager());
            core::ImageViewInfoRequest msaaDepthView(device.getLogicalDevice(), msaaDepth.depthImage);
            msaaDepthView.format = depthFormat;
            msaaDepthView.aspectFlags = vk::ImageAspectFlagBits::eDepth;
            core::ImageUtilities::createImageView(msaaDepthView, msaaDepth.depthImageView);

            vk::UniqueCommandBuffer transitionDepth = core::Utilities::beginSingleTimeCommands(
                device.getLogicalDevice(), commandPool->getCommandPool());
            core::ImageUtilities::transitionImageLayout(transitionDepth.get(), msaaDepth.depthImage,
                vk::ImageLayout::eUndefined, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil);
            core::Utilities::endSingleTimeCommands(device, transitionDepth);

            offscreenResources.depthImageMSAA = std::move(msaaDepth);
        }

        // When upscaling, create display-resolution color images for post-upscale output and UI
        if (upscaling)
        {
            core::ImageInfoRequest displayColorInfo(device.getLogicalDevice(), device.getPhysicalDevice());
            displayColorInfo.width = displayWidth;
            displayColorInfo.height = displayHeight;
            displayColorInfo.format = colorFormat;
            displayColorInfo.tiling = vk::ImageTiling::eOptimal;
            displayColorInfo.usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled
                                   | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
            displayColorInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

            offscreenResources.displayColorImages.reserve(swapChain.getImageCount());
            for (size_t i = 0; i < swapChain.getImageCount(); i++)
            {
                core::ColorImage displayColor;
                core::ImageUtilities::createImage(displayColorInfo, displayColor.colorImage, displayColor.colorImageAllocation, device.getMemoryManager());
                core::ImageViewInfoRequest displayViewReq(device.getLogicalDevice(), displayColor.colorImage);
                displayViewReq.format = colorFormat;
                core::ImageUtilities::createImageView(displayViewReq, displayColor.colorImageView);

                vk::UniqueCommandBuffer transitionCmd = core::Utilities::beginSingleTimeCommands(
                    device.getLogicalDevice(), commandPool->getCommandPool());
                core::ImageUtilities::transitionImageLayout(transitionCmd.get(), displayColor.colorImage,
                    vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::ImageAspectFlagBits::eColor);
                core::Utilities::endSingleTimeCommands(device, transitionCmd);

                updateDescriptorSets(displayColor.descriptorSet, displayColor.colorImageView);
                offscreenResources.displayColorImages.push_back(std::move(displayColor));
            }

            createUpscaleResources(renderWidth, renderHeight, displayWidth, displayHeight);
        }
    }

    void OffScreenViewPort::updateDescriptorSets(vk::DescriptorSet& descriptorSet, const vk::ImageView& imageView) const
    {
        // ImGui descriptor sets are only needed in editor mode (to display offscreen result via ImGui::Image)
        if (ImGui::GetCurrentContext())
        {
            descriptorSet = ImGui_ImplVulkan_AddTexture(sampler, imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }

    void OffScreenViewPort::createSampler()
    {
        vk::SamplerCreateInfo samplerInfo{};
        samplerInfo.magFilter = vk::Filter::eLinear;
        samplerInfo.minFilter = vk::Filter::eLinear;
        samplerInfo.addressModeU = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeV = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeW = vk::SamplerAddressMode::eRepeat;

        samplerInfo.mipmapMode = vk::SamplerMipmapMode::eLinear;

        vk::PhysicalDeviceProperties properties = device.getPhysicalDevice().getProperties();
        float maxAnisotropy = properties.limits.maxSamplerAnisotropy;

        samplerInfo.anisotropyEnable = VK_TRUE;
        samplerInfo.maxAnisotropy = maxAnisotropy;
        samplerInfo.borderColor = vk::BorderColor::eIntOpaqueBlack;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;
        samplerInfo.compareEnable = VK_FALSE;
        samplerInfo.compareOp = vk::CompareOp::eAlways;

        sampler = device.getLogicalDevice().createSampler(samplerInfo);
    }

    void OffScreenViewPort::createUpscaleResources(uint32_t renderWidth, uint32_t renderHeight,
                                                     uint32_t displayWidth, uint32_t displayHeight)
    {
        if (offscreenResources.upscaleResourcesCreated) return;

        vk::Format colorFormat = swapChain.getSceneColorFormat();

        // Motion vector image (R16G16_SFLOAT) at render resolution
        // Use concurrent sharing when async compute uses a dedicated queue family
        {
            const auto& queueIndices = device.getQueueFamilyIndices();
            bool needsConcurrent = queueIndices.hasDedicatedComputeFamily();
            std::array<uint32_t, 2> families = {
                queueIndices.graphicsAndComputeFamily.value_or(0),
                queueIndices.asyncComputeFamily.value_or(0)
            };

            vk::ImageCreateInfo mvImageInfo{};
            mvImageInfo.imageType = vk::ImageType::e2D;
            mvImageInfo.extent = vk::Extent3D(renderWidth, renderHeight, 1);
            mvImageInfo.mipLevels = 1;
            mvImageInfo.arrayLayers = 1;
            mvImageInfo.format = vk::Format::eR16G16Sfloat;
            mvImageInfo.tiling = vk::ImageTiling::eOptimal;
            mvImageInfo.initialLayout = vk::ImageLayout::eUndefined;
            mvImageInfo.usage = vk::ImageUsageFlagBits::eStorage |
                                vk::ImageUsageFlagBits::eSampled |
                                vk::ImageUsageFlagBits::eTransferSrc;
            mvImageInfo.samples = vk::SampleCountFlagBits::e1;

            if (needsConcurrent)
            {
                mvImageInfo.sharingMode = vk::SharingMode::eConcurrent;
                mvImageInfo.queueFamilyIndexCount = 2;
                mvImageInfo.pQueueFamilyIndices = families.data();
            }
            else
            {
                mvImageInfo.sharingMode = vk::SharingMode::eExclusive;
            }

            offscreenResources.motionVectors.image =
                device.getLogicalDevice().createImage(mvImageInfo);

            vk::MemoryRequirements memReq =
                device.getLogicalDevice().getImageMemoryRequirements(
                    offscreenResources.motionVectors.image);

            offscreenResources.motionVectors.allocation =
                device.getMemoryManager().allocate(memReq,
                    vk::MemoryPropertyFlagBits::eDeviceLocal, false,
                    core::GpuResourceType::Image);

            device.getLogicalDevice().bindImageMemory(
                offscreenResources.motionVectors.image,
                offscreenResources.motionVectors.allocation.memory,
                offscreenResources.motionVectors.allocation.offset);

            // Storage view (for compute write)
            core::ImageViewInfoRequest storageView(device.getLogicalDevice(),
                offscreenResources.motionVectors.image,
                vk::Format::eR16G16Sfloat, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(storageView, offscreenResources.motionVectors.imageView);

            // Sampled view (for upscaler read)
            core::ImageViewInfoRequest sampledView(device.getLogicalDevice(),
                offscreenResources.motionVectors.image,
                vk::Format::eR16G16Sfloat, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(sampledView, offscreenResources.motionVectors.sampledView);
        }

        // Reactive/transparency mask (R8_UNORM) at render resolution + the
        // opaque-only scene color copy it is generated from
        {
            core::ImageInfoRequest maskInfo(device.getLogicalDevice(), device.getPhysicalDevice(),
                renderWidth, renderHeight, 1, 1,
                vk::Format::eR8Unorm,
                vk::ImageTiling::eOptimal,
                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                vk::MemoryPropertyFlagBits::eDeviceLocal);

            core::ImageUtilities::createImage(maskInfo,
                offscreenResources.reactiveMask.image,
                offscreenResources.reactiveMask.allocation,
                device.getMemoryManager());

            core::ImageViewInfoRequest maskView(device.getLogicalDevice(),
                offscreenResources.reactiveMask.image,
                vk::Format::eR8Unorm, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(maskView, offscreenResources.reactiveMask.imageView);

            core::ImageInfoRequest preTransInfo(device.getLogicalDevice(), device.getPhysicalDevice(),
                renderWidth, renderHeight, 1, 1,
                colorFormat,
                vk::ImageTiling::eOptimal,
                vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eDeviceLocal);

            core::ImageUtilities::createImage(preTransInfo,
                offscreenResources.preTransparencyColor.image,
                offscreenResources.preTransparencyColor.allocation,
                device.getMemoryManager());

            core::ImageViewInfoRequest preTransView(device.getLogicalDevice(),
                offscreenResources.preTransparencyColor.image,
                colorFormat, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(preTransView, offscreenResources.preTransparencyColor.imageView);
        }

        // Upscale output image at display resolution
        // Use R16G16B16A16_SFLOAT because SRGB formats don't support storage writes
        {
            vk::Format upscaleOutputFormat = vk::Format::eR16G16B16A16Sfloat;

            core::ImageInfoRequest outputInfo(device.getLogicalDevice(), device.getPhysicalDevice(),
                displayWidth, displayHeight, 1, 1,
                upscaleOutputFormat,
                vk::ImageTiling::eOptimal,
                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                vk::ImageUsageFlagBits::eColorAttachment,
                vk::MemoryPropertyFlagBits::eDeviceLocal);

            core::ImageUtilities::createImage(outputInfo,
                offscreenResources.upscaleOutput.image,
                offscreenResources.upscaleOutput.allocation,
                device.getMemoryManager());

            core::ImageViewInfoRequest outputView(device.getLogicalDevice(),
                offscreenResources.upscaleOutput.image,
                upscaleOutputFormat, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(outputView, offscreenResources.upscaleOutput.imageView);

            // Create ImGui descriptor for display
            updateDescriptorSets(offscreenResources.upscaleOutput.descriptorSet,
                                 offscreenResources.upscaleOutput.imageView);
        }

        // 1x1 exposure texture for Streamline exposure tag
        {
            core::ImageInfoRequest expInfo(device.getLogicalDevice(), device.getPhysicalDevice(),
                1, 1, 1, 1,
                vk::Format::eR32Sfloat,
                vk::ImageTiling::eOptimal,
                vk::ImageUsageFlagBits::eSampled |
                vk::ImageUsageFlagBits::eTransferDst |
                vk::ImageUsageFlagBits::eTransferSrc,
                vk::MemoryPropertyFlagBits::eDeviceLocal);

            core::ImageUtilities::createImage(expInfo,
                offscreenResources.exposureImage.image,
                offscreenResources.exposureImage.allocation,
                device.getMemoryManager());

            core::ImageViewInfoRequest expView(device.getLogicalDevice(),
                offscreenResources.exposureImage.image,
                vk::Format::eR32Sfloat, vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(expView, offscreenResources.exposureImage.imageView);
        }

        offscreenResources.upscaleResourcesCreated = true;
        // VK-1662: no previous-frame depth copies here any more - the motion vectors read this frame's depth, and
        // the VFX depth collision (their only consumer) creates them lazily in render().
    }

    void OffScreenViewPort::cleanupUpscaleResources()
    {
        if (!offscreenResources.upscaleResourcesCreated) return;

        vk::Device vkDevice = device.getLogicalDevice();

        // Motion vectors
        if (offscreenResources.motionVectors.sampledView)
            vkDevice.destroyImageView(offscreenResources.motionVectors.sampledView);
        if (offscreenResources.motionVectors.imageView)
            vkDevice.destroyImageView(offscreenResources.motionVectors.imageView);
        if (offscreenResources.motionVectors.image)
            vkDevice.destroyImage(offscreenResources.motionVectors.image);
        if (offscreenResources.motionVectors.allocation)
            device.getMemoryManager().free(offscreenResources.motionVectors.allocation);
        offscreenResources.motionVectors = {};

        // Reactive mask + opaque color copy
        if (offscreenResources.reactiveMask.imageView)
            vkDevice.destroyImageView(offscreenResources.reactiveMask.imageView);
        if (offscreenResources.reactiveMask.image)
            vkDevice.destroyImage(offscreenResources.reactiveMask.image);
        if (offscreenResources.reactiveMask.allocation)
            device.getMemoryManager().free(offscreenResources.reactiveMask.allocation);
        offscreenResources.reactiveMask = {};

        if (offscreenResources.preTransparencyColor.imageView)
            vkDevice.destroyImageView(offscreenResources.preTransparencyColor.imageView);
        if (offscreenResources.preTransparencyColor.image)
            vkDevice.destroyImage(offscreenResources.preTransparencyColor.image);
        if (offscreenResources.preTransparencyColor.allocation)
            device.getMemoryManager().free(offscreenResources.preTransparencyColor.allocation);
        offscreenResources.preTransparencyColor = {};

        // Upscale output
        if (offscreenResources.upscaleOutput.descriptorSet && ImGui::GetCurrentContext())
            ImGui_ImplVulkan_RemoveTexture(offscreenResources.upscaleOutput.descriptorSet);
        if (offscreenResources.upscaleOutput.imageView)
            vkDevice.destroyImageView(offscreenResources.upscaleOutput.imageView);
        if (offscreenResources.upscaleOutput.image)
            vkDevice.destroyImage(offscreenResources.upscaleOutput.image);
        if (offscreenResources.upscaleOutput.allocation)
            device.getMemoryManager().free(offscreenResources.upscaleOutput.allocation);
        offscreenResources.upscaleOutput = {};

        // Exposure image
        if (offscreenResources.exposureImage.imageView)
            vkDevice.destroyImageView(offscreenResources.exposureImage.imageView);
        if (offscreenResources.exposureImage.image)
            vkDevice.destroyImage(offscreenResources.exposureImage.image);
        if (offscreenResources.exposureImage.allocation)
            device.getMemoryManager().free(offscreenResources.exposureImage.allocation);
        offscreenResources.exposureImage = {};

        cleanupPrevFrameDepthResources();

        offscreenResources.upscaleResourcesCreated = false;
    }

    void OffScreenViewPort::createPrevFrameDepthResources(uint32_t width, uint32_t height)
    {
        if (offscreenResources.prevFrameDepthCreated) return;

        vk::Format depthFormat = swapChain.getSwapchainDepthStencilFormat();
        const auto& queueIndices = device.getQueueFamilyIndices();
        bool needsConcurrent = queueIndices.hasDedicatedComputeFamily();

        std::array<uint32_t, 2> families = {
            queueIndices.graphicsAndComputeFamily.value_or(0),
            queueIndices.asyncComputeFamily.value_or(0)
        };

        for (uint32_t i = 0; i < core::MAX_FRAMES_IN_FLIGHT; ++i)
        {
            vk::ImageCreateInfo imageInfo{};
            imageInfo.imageType = vk::ImageType::e2D;
            imageInfo.extent = vk::Extent3D(width, height, 1);
            imageInfo.mipLevels = 1;
            imageInfo.arrayLayers = 1;
            imageInfo.format = depthFormat;
            imageInfo.tiling = vk::ImageTiling::eOptimal;
            imageInfo.initialLayout = vk::ImageLayout::eUndefined;
            imageInfo.usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
            imageInfo.samples = vk::SampleCountFlagBits::e1;

            if (needsConcurrent)
            {
                imageInfo.sharingMode = vk::SharingMode::eConcurrent;
                imageInfo.queueFamilyIndexCount = 2;
                imageInfo.pQueueFamilyIndices = families.data();
            }
            else
            {
                imageInfo.sharingMode = vk::SharingMode::eExclusive;
            }

            offscreenResources.prevFrameDepth[i].image =
                device.getLogicalDevice().createImage(imageInfo);

            vk::MemoryRequirements memReq =
                device.getLogicalDevice().getImageMemoryRequirements(
                    offscreenResources.prevFrameDepth[i].image);

            offscreenResources.prevFrameDepth[i].allocation =
                device.getMemoryManager().allocate(memReq,
                    vk::MemoryPropertyFlagBits::eDeviceLocal, false,
                    core::GpuResourceType::Image);

            device.getLogicalDevice().bindImageMemory(
                offscreenResources.prevFrameDepth[i].image,
                offscreenResources.prevFrameDepth[i].allocation.memory,
                offscreenResources.prevFrameDepth[i].allocation.offset);

            core::ImageViewInfoRequest viewReq(device.getLogicalDevice(),
                offscreenResources.prevFrameDepth[i].image,
                depthFormat, vk::ImageAspectFlagBits::eDepth,
                vk::ImageViewType::e2D, 1, 1);
            core::ImageUtilities::createImageView(viewReq,
                offscreenResources.prevFrameDepth[i].imageView);
        }

        offscreenResources.prevFrameDepthCreated = true;
    }

    void OffScreenViewPort::cleanupPrevFrameDepthResources()
    {
        if (!offscreenResources.prevFrameDepthCreated) return;

        vk::Device vkDevice = device.getLogicalDevice();

        for (uint32_t i = 0; i < core::MAX_FRAMES_IN_FLIGHT; ++i)
        {
            if (offscreenResources.prevFrameDepth[i].imageView)
                vkDevice.destroyImageView(offscreenResources.prevFrameDepth[i].imageView);
            if (offscreenResources.prevFrameDepth[i].image)
                vkDevice.destroyImage(offscreenResources.prevFrameDepth[i].image);
            if (offscreenResources.prevFrameDepth[i].allocation)
                device.getMemoryManager().free(offscreenResources.prevFrameDepth[i].allocation);
            offscreenResources.prevFrameDepth[i] = {};
        }

        offscreenResources.prevFrameDepthCreated = false;
    }

    void OffScreenViewPort::setRaycastCursorUV(const glm::vec2& uv)
    {
        renderPassHandler->setRaycastCursorUV(uv);
    }

    void OffScreenViewPort::clearRaycastCursor()
    {
        renderPassHandler->clearRaycastCursor();
    }

    terrain::TerrainHitResult OffScreenViewPort::getTerrainHitResult() const
    {
        return renderPassHandler->getTerrainHitResult();
    }

    void OffScreenViewPort::setBrushOverlayParams(float radius, float falloff, float shape, float stampRotation)
    {
        renderPassHandler->setBrushOverlayParams(radius, falloff, shape, stampRotation);
    }

    void OffScreenViewPort::setStampOverlay(vk::Buffer buffer, uint32_t width, uint32_t height, float rotation)
    {
        renderPassHandler->setStampOverlay(buffer, width, height, rotation);
    }

    void OffScreenViewPort::clearStampOverlay()
    {
        renderPassHandler->clearStampOverlay();
    }
}
