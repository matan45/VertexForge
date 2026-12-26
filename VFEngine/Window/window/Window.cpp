#include "Window.hpp"
#include "resource/ResourceManager.hpp"
#include "asset/AssetRef.hpp"
#include "resource/PathResolver.hpp"
#include "print/Log.hpp"
#include <filesystem>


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
			auto iconData = resource::ResourceManager::loadTextureAsync(asset::AssetRef::fromPath(std::string(iconPath)));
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

