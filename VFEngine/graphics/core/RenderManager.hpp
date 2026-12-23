#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "BlitSource.hpp"
#include "GraphicsConstants.hpp"
#include "SwapchainRecreatePolicy.hpp"
#include <memory>
#include <vector>
#include <functional>
#include <atomic>

namespace window {
	class Window;
}

namespace render {
	class RenderPassHandler;
}

namespace imguiPass {
	class ImguiRender;
}

namespace core {
	class Device;
	class SwapChain;
	class CommandPool;
	class DeferredDeletionQueue;

	using ResizeCallback = std::function<void()>;
	// Returns the offscreen image to present for this swapchain image, and its size (used to blit to swapchain in runtime)
	using BlitSourceProvider = std::function<BlitSource(uint32_t imageIndex)>;

	class RenderManager
	{
	private:
		Device& device;
		SwapChain& swapChain;
		const window::Window* window;  // Non-owning pointer
		bool imguiEnabled;
		std::unique_ptr<CommandPool> commandPool;
		std::unique_ptr<imguiPass::ImguiRender> imguiRender;
		std::unique_ptr<DeferredDeletionQueue> deletionQueue;
		mutable ResizeCallback onResizeCallback;
		BlitSourceProvider blitSourceProvider;

		// (removed: presentRenderPass + presentFrameBuffers — now uses dynamic rendering)

		// Per-frame synchronization objects (indexed by currentFrame)
		std::vector<vk::Semaphore> imageAvailableSemaphores;
		std::vector<vk::Fence> inFlightFences;

		// Per-swapchain-image semaphores (indexed by imageIndex)
		std::vector<vk::Semaphore> renderFinishedSemaphores;

		// Track which fence is associated with each swapchain image
		std::vector<vk::Fence> imagesInFlight;

		uint32_t currentFrame = 0;
		uint64_t globalFrameCounter = 0;
		inline static std::atomic<uint32_t> imageIndex{0};
		// Static (like imageIndex) so a render-extent reallocation triggered deep in the offscreen
		// pass (VK-1531 dynamic resolution) can request the one-frame ImGui skip without a handle to
		// the RenderManager instance. Single active RenderManager drives frame flow (see imageIndex).
		inline static std::atomic<bool> skipNextImguiRender{false};
		inline static DeferredDeletionQueue* globalDeletionQueue;

		// VK-1812: the worst acquire/present result since the main thread last took it. Raised on the render
		// thread, taken on the main thread (RenderController::recreateSwapchainIfStale), which recreates the
		// swapchain through its regular resize path. The render thread never recreates anything itself.
		std::atomic<SwapchainStatus> pendingSwapchainStatus{ SwapchainStatus::Ok };
		// A failed acquire other than out-of-date/suboptimal was logged (render thread only).
		bool acquireFailureLogged = false;

		void raiseSwapchainStatus(SwapchainStatus status);

		// VK-1673: one renderFinishedSemaphores / imagesInFlight entry per swapchain image. The device must be idle.
		void resizeImageSyncObjects();

		void drawPresentClear(const vk::CommandBuffer& commandBuffer, uint32_t imageIdx) const;

	public:
		explicit RenderManager(Device& device, SwapChain& swapChain, const window::Window* window, bool imguiEnabled = true);
		~RenderManager();

		void init();

		void render(const std::function<void()>& preRenderCallback = {});

		void recreate(uint32_t width, uint32_t height);

		/// VK-1812: returns the worst swapchain status reported since the last call and clears it.
		/// Main thread, while the render thread is idle.
		SwapchainStatus takeSwapchainStatus();

		static uint32_t getImageIndex() { return imageIndex.load(std::memory_order_acquire); }
		static DeferredDeletionQueue* getGlobalDeletionQueue() { return globalDeletionQueue; }

		void setResizeCallback(ResizeCallback callback) { onResizeCallback = std::move(callback); }
		void setBlitSourceProvider(BlitSourceProvider provider) { blitSourceProvider = std::move(provider); }

		/// Main thread: snapshot ImGui draw data for render thread consumption.
		void snapshotImGuiDrawData();

		/// Whether ImGui is enabled (to know if snapshot is needed).
		bool isImguiEnabled() const { return imguiEnabled; }

		/// Skip ImGui rendering for the next frame (e.g. after resize invalidates draw data)
		void skipImguiNextFrame() { skipNextImguiRender.store(true); }

		/// Same one-frame skip, callable without a RenderManager instance (VK-1531).
		static void requestSkipImguiNextFrame() { skipNextImguiRender.store(true); }

		// Access for systems that need deferred deletion
		DeferredDeletionQueue* getDeletionQueue() { return deletionQueue.get(); }

		void cleanUp() const;

	private:
		void draw(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);

		void present(uint32_t frameIndex);
	};
}


