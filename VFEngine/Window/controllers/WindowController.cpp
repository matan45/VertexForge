#include "WindowController.hpp"
#include "../window/WindowContext.hpp"

namespace controllers {
	void WindowController::init(PFN_vkGetInstanceProcAddr vulkanLoader, bool loadEditorIcon) {
		window::WindowContext::init(vulkanLoader, loadEditorIcon);
	}

	void WindowController::cleanUp() {
		window::WindowContext::cleanup();
	}

	window::Window* WindowController::getWindow() {
		return window::WindowContext::getWindow();
	}
}