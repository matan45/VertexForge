#include "Window.hpp"
#include "resource/ResourceManager.hpp"
#include "asset/AssetRef.hpp"
#include "resource/PathResolver.hpp"
#include "print/Log.hpp"
#include <filesystem>
#include <vector>


namespace window {
	void Window::initWindow(PFN_vkGetInstanceProcAddr vulkanLoader, bool loadEditorIcon)
	{
		// VK-1832: GLFW otherwise loads the Vulkan loader DLL itself and creates the window surface outside Streamline's
		// interposer, while the engine destroys it through the interposer (Device::cleanUp); Streamline 2.14 hooks
		// vkCreateWin32SurfaceKHR / vkDestroySurfaceKHR and records the surface's window. GLFW copies this hint in
		// glfwInit, so it must come first, and GLFW makes its first Vulkan call only later, lazily
		// (glfwGetRequiredInstanceExtensions in Device::getRequiredExtensions, after UpscaleManager::initStreamline).
		glfwInitVulkanLoader(vulkanLoader);
		if (!glfwInit()) {
			vfLogError("Unable to initialize GLFW");
		}

		glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
		glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
		glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);

		window = glfwCreateWindow(width, height, "VertexForge", nullptr, nullptr);

		if (window == nullptr) {
			vfLogError("Failed to create GLFW window");
		}

		glfwSetWindowUserPointer(window, this); // Set the user pointer to access the class
		glfwSetFramebufferSizeCallback(window, framebufferResizeCallback);
		glfwSetWindowIconifyCallback(window, windowIconifyCallback);
		glfwSetWindowFocusCallback(window, windowFocusCallback);

		// The window was created maximized before the size callback existed, so nobody reported its real size (VK-1819).
		glfwGetFramebufferSize(window, &width, &height);

		if (loadEditorIcon)
		{
			setWindowIcon(resource::PathResolver::resolveEnginePath("../../resources/editor/window-icon.vfImage"));
		}
	}

	uint32_t Window::getRefreshRate() const
	{
		// In windowed mode glfwGetWindowMonitor returns null; fall back to primary.
		GLFWmonitor* monitor = window ? glfwGetWindowMonitor(window) : nullptr;
		if (!monitor) monitor = glfwGetPrimaryMonitor();
		if (!monitor) return 0u;
		const GLFWvidmode* mode = glfwGetVideoMode(monitor);
		return (mode && mode->refreshRate > 0) ? static_cast<uint32_t>(mode->refreshRate) : 0u;
	}

	placement::FrameInsets Window::frameInsets() const
	{
		placement::FrameInsets frame;
		glfwGetWindowFrameSize(window, &frame.left, &frame.top, &frame.right, &frame.bottom);
		return frame;
	}

	placement::Rect Window::currentWorkArea() const
	{
		int monitorCount = 0;
		GLFWmonitor** monitors = glfwGetMonitors(&monitorCount); // the primary one first
		std::vector<placement::Rect> workAreas(static_cast<std::size_t>(monitorCount));
		for (int i = 0; i < monitorCount; ++i)
		{
			placement::Rect& area = workAreas[static_cast<std::size_t>(i)];
			glfwGetMonitorWorkarea(monitors[i], &area.x, &area.y, &area.width, &area.height);
		}
		if (workAreas.empty()) return {};

		placement::Rect content;
		glfwGetWindowPos(window, &content.x, &content.y);
		glfwGetWindowSize(window, &content.width, &content.height);
		return workAreas[placement::mostOverlapping(content, workAreas)];
	}

	WindowState Window::state() const
	{
		WindowState result;
		if (!window) return result;

		glfwGetFramebufferSize(window, &result.width, &result.height);
		glfwGetWindowContentScale(window, &result.contentScale, nullptr);
		result.maximized = glfwGetWindowAttrib(window, GLFW_MAXIMIZED) == GLFW_TRUE;
		result.minimized = glfwGetWindowAttrib(window, GLFW_ICONIFIED) == GLFW_TRUE;
		result.focused = glfwGetWindowAttrib(window, GLFW_FOCUSED) == GLFW_TRUE;
		result.limits = placement::contentLimits(currentWorkArea(), frameInsets());
		return result;
	}

	bool Window::resizeContent(int newWidth, int newHeight)
	{
		if (!window) return false;

		// Read before the restore: the window stays on the monitor the user sees it on.
		const placement::Rect workArea = currentWorkArea();
		if (!placement::withinLimits(newWidth, newHeight, placement::contentLimits(workArea, frameInsets()))) return false;

		// glfwSetWindowSize alone would leave the window marked maximized.
		if (glfwGetWindowAttrib(window, GLFW_MAXIMIZED) == GLFW_TRUE)
		{
			glfwRestoreWindow(window);
		}
		glfwSetWindowSize(window, newWidth, newHeight);

		placement::Rect content;
		glfwGetWindowPos(window, &content.x, &content.y);
		glfwGetWindowSize(window, &content.width, &content.height);
		const placement::Rect inside = placement::keepInside(content, frameInsets(), workArea);
		if (inside.x != content.x || inside.y != content.y)
		{
			glfwSetWindowPos(window, inside.x, inside.y);
		}
		return true;
	}

	void Window::setMaximized(bool maximized)
	{
		if (!window) return;
		if (maximized)
		{
			glfwMaximizeWindow(window);
		}
		else
		{
			glfwRestoreWindow(window);
		}
	}

	void Window::framebufferResizeCallback(GLFWwindow* window, int width, int height)
	{
		auto userWindow = static_cast<Window*>(glfwGetWindowUserPointer(window));
		userWindow->width = width;
		userWindow->height = height;
		userWindow->isResized = true;
	}

	void Window::windowIconifyCallback(GLFWwindow* window, int iconified)
	{
		auto userWindow = static_cast<Window*>(glfwGetWindowUserPointer(window));
		userWindow->isMinimized = (iconified == GLFW_TRUE);
		userWindow->minimizeStateChanged = true;
	}

	void Window::windowFocusCallback(GLFWwindow* window, int focused)
	{
		auto userWindow = static_cast<Window*>(glfwGetWindowUserPointer(window));
		userWindow->isFocused = (focused == GLFW_TRUE);
		userWindow->focusStateChanged = true;
	}

	vk::SurfaceKHR Window::createWindowSurface(const vk::UniqueInstance& instance) const
	{
		VkSurfaceKHR rawSurface;
		VkResult result = glfwCreateWindowSurface(*instance, window, nullptr, &rawSurface);
		vfLogAssert(result != VK_SUCCESS,
			"failed to create window surface!");

		return vk::SurfaceKHR(rawSurface);
	}

	void Window::cleanup()
	{
		glfwDestroyWindow(window);
		glfwTerminate();
	}

	void Window::closeWindow()
	{
		glfwSetWindowShouldClose(window, true);
	}

	void Window::pollEvents() const
	{
		glfwPollEvents();
	}

	bool Window::shouldClose() const
	{
		return glfwWindowShouldClose(window);
	}

	void Window::setTitle(const std::string& title) {
		if (window) {
			glfwSetWindowTitle(window, title.c_str());
		}
	}

	void Window::setWindowIcon(std::string_view iconPath) {
		try {
			auto iconData = resource::ResourceManager::loadTextureAsync(asset::AssetRef::fromPath(std::string(iconPath)),
				resource::LoadHint{.importance = resource::LoadImportance::Critical}); // this thread waits for it
			auto dataPtr = iconData.get();
			if (!dataPtr || dataPtr->mipData.empty()) {
				vfLogError("Failed to load window icon: {}", iconPath);
				return;
			}
			if (dataPtr->compressionFormat != resource::TextureCompressionFormat::Uncompressed) {
				vfLogError("Window icon must be uncompressed (re-import with Uncompressed mode): {}", iconPath);
				return;
			}

			GLFWimage icon;
			icon.width = static_cast<int>(dataPtr->width);
			icon.height = static_cast<int>(dataPtr->height);
			icon.pixels = const_cast<unsigned char*>(dataPtr->mipData[0].data.data());

			glfwSetWindowIcon(window, 1, &icon);
		} catch (const std::exception& e) {
			vfLogError("Failed to set window icon from '{}': {}", iconPath, e.what());
		}
	}

}

