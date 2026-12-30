#pragma once
#define GLFW_INCLUDE_VULKAN
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "GLFW/glfw3.h"
#include "WindowPlacement.hpp"
#include <string_view>


namespace window {
	// VK-1819: the window as the window system reports it now. Sizes are the client area in framebuffer pixels.
	struct WindowState
	{
		int width{ 0 }; // 0 while minimized
		int height{ 0 };
		float contentScale{ 1.0f };
		bool maximized{ false };
		bool minimized{ false };
		bool focused{ false };
		placement::SizeLimits limits; // what resizeContent accepts on the monitor the window is on
	};

	class Window
	{
	private:
		GLFWwindow* window{ nullptr };
		bool isResized{ false };
		bool isMinimized{ false };
		bool isFocused{ true };
		bool minimizeStateChanged{ false };
		bool focusStateChanged{ false };
		int width{ 1024 };
		int height{ 768 };


		static void framebufferResizeCallback(GLFWwindow* window, int width, int height);
		static void windowIconifyCallback(GLFWwindow* window, int iconified);
		static void windowFocusCallback(GLFWwindow* window, int focused);

		placement::FrameInsets frameInsets() const;
		// Of the monitor that shows most of the window.
		placement::Rect currentWorkArea() const;

	public:
		explicit Window() = default;
		~Window() = default;

		vk::SurfaceKHR createWindowSurface(const vk::UniqueInstance& instance) const;

		// vulkanLoader: the vkGetInstanceProcAddr GLFW uses for every Vulkan call, handed to glfwInitVulkanLoader
		// before glfwInit (VK-1832: Streamline's interposer).
		void initWindow(PFN_vkGetInstanceProcAddr vulkanLoader, bool loadEditorIcon = true);
		void cleanup();
		void closeWindow();
		void pollEvents() const;
		bool shouldClose() const;
		
		bool isWindowResized() const { return isResized; }
		void resetResizeFlag() { isResized = false; }
		
		bool isWindowMinimized() const { return isMinimized; }
		bool hasMinimizeStateChanged() const { return minimizeStateChanged; }
		void resetMinimizeStateChanged() { minimizeStateChanged = false; }
		
		bool isWindowFocused() const { return isFocused; }
		bool hasFocusStateChanged() const { return focusStateChanged; }
		void resetFocusStateChanged() { focusStateChanged = false; }

		uint32_t getWidth() const { return width; }
		uint32_t getHeight() const { return height; }

		// Refresh rate (Hz) of the monitor the window is on (0 if unavailable).
		uint32_t getRefreshRate() const;

		// VK-1819. Main thread only. The two setters send the size callback before they return, so call them only while
		// the render thread is idle and no frame task runs: before the frame graph executes.
		WindowState state() const;
		// Restores a maximized window, sets the client size, then moves the window only as far as its frame needs to
		// stay on its monitor. False (and nothing changes) when the size is outside state().limits.
		bool resizeContent(int newWidth, int newHeight);
		void setMaximized(bool maximized);

		GLFWwindow* getWindowPtr() const { return window; }

		void setTitle(const std::string& title);
		void setWindowIcon(std::string_view iconPath);
	};
}


