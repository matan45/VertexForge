#pragma once
#include <cstdint>

namespace core
{
	/// VK-1673: the offscreen image a frame presents and the size it was rendered at. RenderManager::draw blits all of it
	/// to the swapchain image. It is in eShaderReadOnlyOptimal. Free of Vulkan headers, so Core's facades can pass it on.
	struct BlitSource
	{
		void* image = nullptr; // VkImage; null = nothing to blit
		uint32_t width = 0;
		uint32_t height = 0;
	};
}
