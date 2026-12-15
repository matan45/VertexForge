#include "WindowContext.hpp"

namespace window {
	void WindowContext::init(PFN_vkGetInstanceProcAddr vulkanLoader, bool loadEditorIcon)
	{
		mainWindow = std::make_unique<Window>();
		mainWindow->initWindow(vulkanLoader, loadEditorIcon);
	}

	void WindowContext::cleanup()
	{
		mainWindow.reset();
	}

}