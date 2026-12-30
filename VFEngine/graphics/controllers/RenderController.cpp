#include "RenderController.hpp"
#include "../core/VulkanContext.hpp"
#include "../core/RenderManager.hpp"
#include "../core/RenderThread.hpp"
#include "../core/SwapChain.hpp"
#include "../core/Device.hpp"
#include "../window/Window.hpp"
#include "threading/TaskProfiler.hpp"
#include "print/Log.hpp"
#include <chrono>

namespace controllers {

	RenderController::RenderController(bool imguiEnabled)
		: window{ core::VulkanContext::getWindow() }
		, swapChain{ *core::VulkanContext::getSwapChain() }
		, device{ *core::VulkanContext::getDevice() }
		, renderManager{ std::make_unique<core::RenderManager>(device, swapChain, window, imguiEnabled) }
	{
	}

	// VK-1854: there is no render thread before init() and after stopRenderThread(), which both hosts call early in
	// cleanUp(). Their resize and display-settings subscriptions outlive it (a plugin may publish while it unloads), so
	// render, beginFrame and reSize do nothing then.
	void RenderController::render()
	{
		if (!renderThread) return;
		renderThread->getSynchronizer().endFrame();
	}

	void RenderController::beginFrame()
	{
		if (!renderThread) return;
		renderThread->getSynchronizer().beginFrame();
	}

	void RenderController::reSize()
	{
		// Not only the wait: no frame will be presented any more, and the recreate would rebuild the swapchain and,
		// through the resize callback, every offscreen target in the middle of the teardown.
		if (!renderThread) return;
		renderThread->getSynchronizer().waitUntilIdle();
		device.getLogicalDevice().waitIdle();
		swapChain.recreate(window->getWidth(), window->getHeight());
		renderManager->recreate(window->getWidth(), window->getHeight());

		// Skip ImGui rendering for the next frame — the current frame's draw data
		// references descriptor sets that were just destroyed by the recreate.
		renderManager->skipImguiNextFrame();
	}

	void RenderController::recreateSwapchainIfStale(bool resizeEventPending)
	{
		// Taken even when a resize is pending: that resize recreates the swapchain, and if the status still
		// holds afterwards the next acquire or present reports it again.
		const core::SwapchainStatus status = renderManager->takeSwapchainStatus();
		if (status == core::SwapchainStatus::Ok || resizeEventPending) return;

		vk::Extent2D surfaceExtent{};
		try
		{
			surfaceExtent = device.getPhysicalDevice().getSurfaceCapabilitiesKHR(device.getSurface()).currentExtent;
		}
		catch (const vk::SystemError& e)
		{
			// SwapChain::recreate would query the surface again and throw on the main thread.
			vfLogError("Swapchain {}: cannot query the surface ({})",
			           status == core::SwapchainStatus::OutOfDate ? "out of date" : "suboptimal", e.what());
			return;
		}

		const vk::Extent2D swapchainExtent = swapChain.getDisplayExtent();
		if (!core::shouldRecreateSwapchain(status, surfaceExtent.width, surfaceExtent.height,
		                                   swapchainExtent.width, swapchainExtent.height))
		{
			return;
		}

		vfLogDebug("Swapchain {} at {}x{} (surface {}x{}): recreating",
		           status == core::SwapchainStatus::OutOfDate ? "out of date" : "suboptimal",
		           swapchainExtent.width, swapchainExtent.height, surfaceExtent.width, surfaceExtent.height);
		reSize();
	}

	RenderController::~RenderController() = default;

	void RenderController::init()
	{
		renderManager->init();

		renderThread = std::make_unique<core::RenderThread>();
		renderThread->start([this](uint32_t) { renderThreadCallback(); });
		vfLogInfo("RenderController: Render thread enabled");
	}

	void RenderController::renderThreadCallback()
	{
		if (!threading::TaskProfiler::instance().isEnabled())
		{
			renderManager->render(preRenderCallback);
			return;
		}

		using Clock = std::chrono::high_resolution_clock;

		const uint32_t renderThreadId = threading::profilerLaneId(threading::ProfilerLane::RenderThread);

		std::vector<threading::TaskProfileEntry> entries;

		auto profileBlock = [&](const char* name, auto&& fn) {
			auto t0 = Clock::now();
			fn();
			auto t1 = Clock::now();

			threading::TaskProfileEntry entry;
			entry.name = name;
			entry.threadId = renderThreadId;
			// Absolute high_resolution_clock ns — same epoch as the task-graph worker
			// bars (TaskGraphBuilder), so this render-thread bar aligns on the timeline.
			entry.startTimeNs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count());
			entry.endTimeNs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(t1.time_since_epoch()).count());
			entries.push_back(entry);
		};

		profileBlock("SwapchainPresent", [this] { renderManager->render(preRenderCallback); });

		threading::TaskProfiler::instance().appendToLatestFrame(entries);
	}

	void RenderController::stopRenderThread()
	{
		if (renderThread)
		{
			renderThread->stop();
			renderThread.reset();
		}
		device.getLogicalDevice().waitIdle();
	}

	void RenderController::cleanUp()
	{
		stopRenderThread();
		renderManager->cleanUp();
	}

	void RenderController::setResizeCallback(core::ResizeCallback callback)
	{
		renderManager->setResizeCallback(std::move(callback));
	}

	void RenderController::setBlitSourceProvider(core::BlitSourceProvider provider)
	{
		renderManager->setBlitSourceProvider(std::move(provider));
	}

	void RenderController::snapshotImGuiDrawData()
	{
		renderManager->snapshotImGuiDrawData();
	}

}
