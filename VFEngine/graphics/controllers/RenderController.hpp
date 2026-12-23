#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "../core/BlitSource.hpp"
#include <memory>
#include <functional>

namespace window
{
    class Window;
}

namespace core
{
    class SwapChain;
    class Device;
    class RenderManager;
    class RenderThread;
    using ResizeCallback = std::function<void()>;
    using BlitSourceProvider = std::function<BlitSource(uint32_t imageIndex)>;
}

namespace controllers
{
    class RenderController
    {
    private:
        const window::Window* window; // Non-owning pointer
        core::SwapChain& swapChain;
        core::Device& device;
        std::unique_ptr<core::RenderManager> renderManager;
        std::unique_ptr<core::RenderThread> renderThread;
        std::function<void()> preRenderCallback;

        void renderThreadCallback();

    public:
        explicit RenderController(bool imguiEnabled = true);
        ~RenderController();

        void init();
        void cleanUp();
        void stopRenderThread();

        /// Waits for the render thread and the GPU, then recreates the swapchain and what depends on it. Does nothing
        /// without a render thread (before init(), after stopRenderThread()), like render() and beginFrame() (VK-1854).
        void reSize();

        /// VK-1812: main thread, after beginFrame() (render thread idle) and before the frame's tasks. When the
        /// render thread reported the swapchain out of date, or suboptimal at a size the surface no longer has,
        /// recreates it through reSize(). Does nothing when a window resize is already pending this frame
        /// (resizeEventPending): the WindowState exclusive stage resizes through the same path.
        void recreateSwapchainIfStale(bool resizeEventPending);

        /// Signals the render thread that a frame is ready. Does nothing without a render thread.
        void render();

        /// Called at the start of each frame to block if the render thread
        /// hasn't finished consuming the previous frame's slot. Does nothing without a render thread.
        void beginFrame();

        void setResizeCallback(core::ResizeCallback callback);
        void setBlitSourceProvider(core::BlitSourceProvider provider);

        /// Set a callback to run on the render thread after swapchain image acquisition.
        /// Use this to move GPU work (e.g. offscreen scene rendering) to the render thread.
        void setPreRenderCallback(std::function<void()> callback) { preRenderCallback = std::move(callback); }

        /// Main thread: generate ImGui draw data and snapshot for render thread.
        void snapshotImGuiDrawData();
    };
}
