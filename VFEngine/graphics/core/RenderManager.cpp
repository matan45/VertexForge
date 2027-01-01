#include "RenderManager.hpp"
#include "Device.hpp"
#include "VulkanMemoryManager.hpp"
#include "SwapChain.hpp"
#include "CommandPool.hpp"
#include "DeferredDeletionQueue.hpp"
#include "DynamicRenderingHelpers.hpp"
#include "memory/GpuAllocationStats.hpp"
#include "print/Log.hpp"
#include "../window/Window.hpp"
#include "../imguiPass/ImguiRender.hpp"
#include "../render/upscaling/UpscaleManager.hpp"

#include <chrono>
#include <thread>

namespace core {


	RenderManager::RenderManager(Device& device, SwapChain& swapChain, const window::Window* window, bool imguiEnabled)
		: device{ device }, swapChain{ swapChain }, window{ window }, imguiEnabled{ imguiEnabled }
	{

	}

	RenderManager::~RenderManager()
	{
		globalDeletionQueue = nullptr;
	}

	void RenderManager::init()
	{
		commandPool = std::make_unique<CommandPool>(device, swapChain);

		if (imguiEnabled)
		{
			imguiRender = std::make_unique<imguiPass::ImguiRender>(device, swapChain, *commandPool, window);
			imguiRender->init();
		}

		deletionQueue = std::make_unique<DeferredDeletionQueue>(device);
		globalDeletionQueue = deletionQueue.get();

		uint32_t imageCount = swapChain.getImageCount();

		// Per-frame sync objects
		imageAvailableSemaphores.resize(MAX_FRAMES_IN_FLIGHT);
		inFlightFences.resize(MAX_FRAMES_IN_FLIGHT);

		// Per-swapchain-image semaphores (as suggested by validation layer)
		renderFinishedSemaphores.resize(imageCount);

		// Track which fence each image is using (initially null)
		imagesInFlight.resize(imageCount, nullptr);

		vk::SemaphoreCreateInfo semaphoreInfo{};
		vk::FenceCreateInfo fenceInfo{vk::FenceCreateFlagBits::eSignaled};

		for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
			imageAvailableSemaphores[i] = device.getLogicalDevice().createSemaphore(semaphoreInfo);
			inFlightFences[i] = device.getLogicalDevice().createFence(fenceInfo);
		}

		for (uint32_t i = 0; i < imageCount; i++) {
			renderFinishedSemaphores[i] = device.getLogicalDevice().createSemaphore(semaphoreInfo);
		}
	}

	void RenderManager::render(const std::function<void()>& preRenderCallback)
	{
		if (window->isWindowMinimized()) {
			// VK-1673: a minimized frame draws and presents nothing, so no fence or VSync paces the main loop (the
			// Runtime used to pace itself on its main-thread offscreen render). Wait a little instead of spinning.
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return;
		}

		// NVIDIA Reflex render-thread markers (re-fetch the published frame token).
		// VK-1830: sent every frame while PCL is supported, also with Reflex Off. The main
		// thread's SimulationStart (or a VK-1840 InputPing just before it) makes the first
		// slPCLSetMarker call, before this thread is kicked.
		auto* reflex = render::upscaling::UpscaleManager::getMutableInstance();
		using FrameMarker = render::upscaling::UpscaleManager::FrameMarker;

		vk::Result result = device.getLogicalDevice().waitForFences(
			1, &inFlightFences[currentFrame], VK_TRUE, UINT64_MAX);
		if (result != vk::Result::eSuccess) {
			vfLogError("failed to wait for in-flight fence");
		}

		uint32_t acquiredImageIndex = 0;
		result = device.getLogicalDevice().acquireNextImageKHR(
			swapChain.getSwapchain(),
			UINT64_MAX,
			imageAvailableSemaphores[currentFrame],
			nullptr,
			&acquiredImageIndex
		);

		if (result == vk::Result::eErrorOutOfDateKHR) {
			// VK-1812: the main thread recreates the swapchain at the top of the next frame
			// (RenderController::recreateSwapchainIfStale, through the regular resize path). Nothing was
			// acquired or signalled and the fence is not reset yet, so skipping this frame is safe.
			raiseSwapchainStatus(SwapchainStatus::OutOfDate);
			return;
		}
		if (result == vk::Result::eSuboptimalKHR) {
			// The image is acquired and its semaphore will signal: render and present it, recreate afterwards.
			raiseSwapchainStatus(SwapchainStatus::Suboptimal);
		}
		else if (result != vk::Result::eSuccess) {
			// Surface or device lost: nothing will signal imageAvailableSemaphores, so a submit waiting on it
			// would hang the queue. Skip the frame; the fence is not reset yet.
			if (!acquireFailureLogged) {
				vfLogError("failed to acquire a swapchain image: {}", vk::to_string(result));
				acquireFailureLogged = true;
			}
			return;
		}

		imageIndex.store(acquiredImageIndex, std::memory_order_release);

		// Check if a previous frame is using this image (wait for it)
		if (imagesInFlight[acquiredImageIndex]) {
			result = device.getLogicalDevice().waitForFences(
				1, &imagesInFlight[acquiredImageIndex], VK_TRUE, UINT64_MAX);
			if (result != vk::Result::eSuccess) {
				vfLogError("failed to wait for image in flight fence");
			}
		}

		if (preRenderCallback)
		{
			preRenderCallback();
		}

		// Mark this image as now being in use by this frame
		imagesInFlight[acquiredImageIndex] = inFlightFences[currentFrame];

		// Reset the fence only after we know we will submit work
		result = device.getLogicalDevice().resetFences(1, &inFlightFences[currentFrame]);
		if (result != vk::Result::eSuccess) {
			vfLogError("failed to reset fence");
		}

		commandPool->resetCommandBuffer(acquiredImageIndex);

		vk::CommandBuffer commandBuffer = commandPool->getCommandBuffer(acquiredImageIndex);

		if (reflex) reflex->setMarkerRender(FrameMarker::RenderSubmitStart);

		// Begin recording commands for the acquired image
		commandBuffer.begin(vk::CommandBufferBeginInfo{});

		// Render the scene using the command buffer for this swapchain image
		draw(commandBuffer, acquiredImageIndex);

		// End command buffer recording
		commandPool->getCommandBuffer(acquiredImageIndex).end();

		// Submit the command buffer for rendering
		// Use per-frame semaphore for wait, per-image semaphore for signal
		vk::SubmitInfo submitInfo{};
		std::array<vk::Semaphore, 1> waitSemaphores = { imageAvailableSemaphores[currentFrame] };
		std::array<vk::Semaphore, 1> signalSemaphores = { renderFinishedSemaphores[acquiredImageIndex] };
		std::array<vk::PipelineStageFlags, 1> waitStages = { vk::PipelineStageFlagBits::eColorAttachmentOutput };

		vk::CommandBuffer cmdBuffer = commandPool->getCommandBuffer(acquiredImageIndex);
		submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
		submitInfo.pWaitSemaphores = waitSemaphores.data();
		submitInfo.pWaitDstStageMask = waitStages.data();
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &cmdBuffer;
		submitInfo.signalSemaphoreCount = static_cast<uint32_t>(signalSemaphores.size());
		submitInfo.pSignalSemaphores = signalSemaphores.data();

		device.submitGraphics(submitInfo, inFlightFences[currentFrame]);

		if (reflex) reflex->setMarkerRender(FrameMarker::RenderSubmitEnd);

		// Present the rendered image (use per-image semaphore)
		if (reflex) reflex->setMarkerRender(FrameMarker::PresentStart);
		present(acquiredImageIndex);
		if (reflex) reflex->setMarkerRender(FrameMarker::PresentEnd);

		// Process deferred deletions for resources that are now safe to destroy
		// Use monotonic frame counter (not wrapping currentFrame) so FRAMES_BEFORE_DELETE works correctly
		if (deletionQueue)
		{
			deletionQueue->processDeletions(globalFrameCounter);
		}
		globalFrameCounter++;

		// Reclaim GPU memory blocks that are now completely empty.
		// Throttled: scans every memory type under the manager mutex, and empty
		// blocks only appear after large unloads — once a second is plenty.
		// The driver's VRAM figures go with it: the status bar and memory_get always show them.
		if ((globalFrameCounter % 64) == 0)
		{
			device.getMemoryManager().reclaimEmptyBlocks();
			device.getMemoryManager().refreshVramBudget();
		}

		// Refresh the memory-diagnostics snapshot a few times a second so the editor
		// window stays live without touching the alloc hot path. Gated on the window
		// being open: the copy takes the allocator mutex, and nothing else reads it.
		if ((globalFrameCounter % 16) == 0 &&
		    memory::GpuAllocationStats::diagnosticsActive.load(std::memory_order_relaxed))
		{
			device.getMemoryManager().refreshDiagnostics();
		}

		// Advance to next frame
		currentFrame = (currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
	}

	void RenderManager::recreate(uint32_t width, uint32_t height)
	{
		if (width == 0 || height == 0) return;  // Skip if minimized

		// Wait for all GPU work to complete before recreating resources
		device.getLogicalDevice().waitIdle();

		commandPool->recreate();  // Reallocate command buffers if needed
		resizeImageSyncObjects();

		if (imguiEnabled)
		{
			imguiRender->recreate();
		}

		// Notify listeners (e.g., OffScreenViewPort for Hi-Z recreation)
		if (onResizeCallback) {
			onResizeCallback();
		}
	}

	void RenderManager::resizeImageSyncObjects()
	{
		// A present-mode change or a new surface may give the swapchain another image count; the arrays kept their
		// startup size and were then indexed past the end (VK-1673). The device is idle, so no fence is pending.
		const uint32_t imageCount = swapChain.getImageCount();
		imagesInFlight.assign(imageCount, vk::Fence{});

		if (renderFinishedSemaphores.size() == imageCount) return;

		for (const auto& semaphore : renderFinishedSemaphores) {
			device.getLogicalDevice().destroySemaphore(semaphore);
		}
		renderFinishedSemaphores.assign(imageCount, vk::Semaphore{});
		for (auto& semaphore : renderFinishedSemaphores) {
			semaphore = device.getLogicalDevice().createSemaphore(vk::SemaphoreCreateInfo{});
		}
	}

	void RenderManager::cleanUp() const
	{
		device.getLogicalDevice().waitIdle();

		// Flush any remaining deferred deletions
		if (deletionQueue)
		{
			deletionQueue->flush();
		}

		commandPool->cleanUp();

		if (imguiEnabled)
		{
			imguiRender->cleanUp();
		}

		for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
			device.getLogicalDevice().destroySemaphore(imageAvailableSemaphores[i]);
			device.getLogicalDevice().destroyFence(inFlightFences[i]);
		}

		for (const auto& semaphore : renderFinishedSemaphores) {
			device.getLogicalDevice().destroySemaphore(semaphore);
		}
	}

	void RenderManager::snapshotImGuiDrawData()
	{
		if (imguiEnabled && imguiRender)
		{
			imguiRender->generateAndSnapshotDrawData();
		}
	}

	void RenderManager::draw(const vk::CommandBuffer& commandBuffer, uint32_t imageIdx)
	{
		if (imguiEnabled)
		{
			if (skipNextImguiRender.exchange(false))
			{
				imguiRender->renderEmpty(commandBuffer, imageIdx);
			}
			else
			{
				imguiRender->render(commandBuffer, imageIdx);
			}
		}
		else if (blitSourceProvider)
		{
			// Blit the offscreen image preRenderCallback rendered for this swapchain image (VK-1673)
			const BlitSource source = blitSourceProvider(imageIdx);
			if (!source.image || source.width == 0 || source.height == 0)
			{
				drawPresentClear(commandBuffer, imageIdx);
				return;
			}
			vk::Image srcImage{ static_cast<VkImage>(source.image) };
			vk::Image dstImage = swapChain.getSwapchainImage(imageIdx);
			// The source brings its own extent: the display extent while the upscaler runs, else the
			// (possibly sub-native) render extent. The swapchain image is always the display extent.
			// VK-1531: blit src(render)->dst(display) so a dynamic-resolution / upscaler-off sub-native
			// render fills the screen (bilinear) instead of landing 1:1 in the corner.
			const vk::Extent2D extent{ source.width, source.height };
			auto displayExtent = swapChain.getDisplayExtent();

			// Transition offscreen image: ShaderReadOnly -> TransferSrc
			vk::ImageMemoryBarrier2 srcBarrier{};
			srcBarrier.srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader | vk::PipelineStageFlagBits2::eColorAttachmentOutput;
			srcBarrier.srcAccessMask = vk::AccessFlagBits2::eShaderRead;
			srcBarrier.dstStageMask = vk::PipelineStageFlagBits2::eTransfer;
			srcBarrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
			srcBarrier.oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
			srcBarrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
			srcBarrier.image = srcImage;
			srcBarrier.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 };

			// Transition swapchain image: Undefined -> TransferDst
			vk::ImageMemoryBarrier2 dstBarrier{};
			dstBarrier.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe;
			dstBarrier.srcAccessMask = {};
			dstBarrier.dstStageMask = vk::PipelineStageFlagBits2::eTransfer;
			dstBarrier.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
			dstBarrier.oldLayout = vk::ImageLayout::eUndefined;
			dstBarrier.newLayout = vk::ImageLayout::eTransferDstOptimal;
			dstBarrier.image = dstImage;
			dstBarrier.subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 };

			std::array<vk::ImageMemoryBarrier2, 2> toTransferBarriers = { srcBarrier, dstBarrier };
			vk::DependencyInfo preBlit{};
			preBlit.imageMemoryBarrierCount = static_cast<uint32_t>(toTransferBarriers.size());
			preBlit.pImageMemoryBarriers = toTransferBarriers.data();
			commandBuffer.pipelineBarrier2KHR(preBlit);

			// Blit
			vk::ImageBlit blitRegion{};
			blitRegion.srcSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 };
			blitRegion.srcOffsets[0] = vk::Offset3D{ 0, 0, 0 };
			blitRegion.srcOffsets[1] = vk::Offset3D{ static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1 };
			blitRegion.dstSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 };
			blitRegion.dstOffsets[0] = vk::Offset3D{ 0, 0, 0 };
			blitRegion.dstOffsets[1] = vk::Offset3D{ static_cast<int32_t>(displayExtent.width), static_cast<int32_t>(displayExtent.height), 1 };

			commandBuffer.blitImage(
				srcImage, vk::ImageLayout::eTransferSrcOptimal,
				dstImage, vk::ImageLayout::eTransferDstOptimal,
				1, &blitRegion, vk::Filter::eLinear);

			// Transition offscreen image back: TransferSrc -> ShaderReadOnly
			srcBarrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
			srcBarrier.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
			srcBarrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader;
			srcBarrier.dstAccessMask = vk::AccessFlagBits2::eShaderRead;
			srcBarrier.oldLayout = vk::ImageLayout::eTransferSrcOptimal;
			srcBarrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;

			// Transition swapchain image: TransferDst -> PresentSrc
			dstBarrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
			dstBarrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
			dstBarrier.dstStageMask = vk::PipelineStageFlagBits2::eBottomOfPipe;
			dstBarrier.dstAccessMask = {};
			dstBarrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
			dstBarrier.newLayout = vk::ImageLayout::ePresentSrcKHR;

			std::array<vk::ImageMemoryBarrier2, 2> toPresentBarriers = { srcBarrier, dstBarrier };
			vk::DependencyInfo postBlit{};
			postBlit.imageMemoryBarrierCount = static_cast<uint32_t>(toPresentBarriers.size());
			postBlit.pImageMemoryBarriers = toPresentBarriers.data();
			commandBuffer.pipelineBarrier2KHR(postBlit);
		}
		else
		{
			drawPresentClear(commandBuffer, imageIdx);
		}
	}

	void RenderManager::drawPresentClear(const vk::CommandBuffer& commandBuffer, uint32_t imageIdx) const
	{
		// Fallback: clear swapchain image to magenta via dynamic rendering (debug: blit source not set)
		vk::Image swapchainImage = swapChain.getSwapchainImage(imageIdx);

		transitionSwapchainForRendering(commandBuffer, swapchainImage);

		auto colorAttach = colorClear(swapChain.getSwapchainImageView(imageIdx),
			vk::ClearColorValue{std::array<float, 4>{1.0f, 0.0f, 1.0f, 1.0f}});

		DynamicRenderingInfo dynInfo{};
		dynInfo.extent = swapChain.getSwapchainExtent();
		dynInfo.colorAttachments = {colorAttach};

		beginDynamicRendering(commandBuffer, dynInfo);
		endDynamicRendering(commandBuffer);

		transitionSwapchainForPresent(commandBuffer, swapchainImage);
	}

	void RenderManager::present(uint32_t imgIndex)
	{
		// Present the image to the screen
		vk::PresentInfoKHR presentInfo{};
		std::array<vk::Semaphore, 1> waitSemaphores = { renderFinishedSemaphores[imgIndex] };
		presentInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
		presentInfo.pWaitSemaphores = waitSemaphores.data();
		std::array<vk::SwapchainKHR, 1> swapChains = { swapChain.getSwapchain() };
		presentInfo.swapchainCount = static_cast<uint32_t>(swapChains.size());
		presentInfo.pSwapchains = swapChains.data();
		presentInfo.pImageIndices = &imgIndex;

		// Lock graphics queue mutex: presentQueue may be the same physical queue as
		// graphicsAndComputeQueue, and brush compute submits from the main thread
		vk::Result result;
		{
			std::lock_guard lock(device.getGraphicsQueueMutex());
			result = device.getPresentQueue().presentKHR(&presentInfo);
		}

		// VK-1812: only reported here; the main thread recreates at the top of the next frame.
		if (result == vk::Result::eErrorOutOfDateKHR) {
			raiseSwapchainStatus(SwapchainStatus::OutOfDate);
		}
		else if (result == vk::Result::eSuboptimalKHR) {
			raiseSwapchainStatus(SwapchainStatus::Suboptimal);
		}
	}

	void RenderManager::raiseSwapchainStatus(SwapchainStatus status)
	{
		SwapchainStatus current = pendingSwapchainStatus.load(std::memory_order_relaxed);
		while (worse(current, status) != current &&
		       !pendingSwapchainStatus.compare_exchange_weak(current, status, std::memory_order_relaxed))
		{
		}
	}

	SwapchainStatus RenderManager::takeSwapchainStatus()
	{
		return pendingSwapchainStatus.exchange(SwapchainStatus::Ok, std::memory_order_relaxed);
	}

}
