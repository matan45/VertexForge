#pragma once

#include <vulkan/vulkan_core.h>

namespace window {
	class Window;
}

namespace controllers {

	class WindowController {
	public:
		// vulkanLoader: the vkGetInstanceProcAddr GLFW uses for every Vulkan call (VK-1832: Streamline's interposer,
		// core::vulkanInstanceProcAddr()).
		static void init(PFN_vkGetInstanceProcAddr vulkanLoader, bool loadEditorIcon = true);
		static window::Window* getWindow();
		static void cleanUp();
	};
}