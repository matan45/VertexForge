#pragma once

#include <cstdint>

// VK-1812: what the render thread saw when it acquired or presented a swapchain image, and whether the main thread
// should recreate the swapchain for it. Header-only, pure and free of Vulkan so the CPU-only Tests project pins it
// (test_swapchain_recreate_policy.cpp). RenderManager raises the status on the render thread; RenderController
// takes it on the main thread at the top of the frame (MainLoop::run) and recreates through its regular resize path.
namespace core
{
    // Ordered by severity: worse() keeps the higher value.
    enum class SwapchainStatus : uint8_t
    {
        Ok = 0,
        Suboptimal = 1,
        OutOfDate = 2
    };

    [[nodiscard]] constexpr SwapchainStatus worse(SwapchainStatus a, SwapchainStatus b) noexcept
    {
        return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
    }

    // surfaceWidth/Height: the surface's currentExtent (UINT32_MAX when the swapchain decides the size).
    // swapchainWidth/Height: the extent the swapchain was created with.
    //  - Ok: nothing to do.
    //  - A zero surface (minimised window): nothing can be created. The next acquire reports the status again.
    //  - OutOfDate: the swapchain can no longer present, so it is recreated.
    //  - Suboptimal: it still presents. It is recreated only when the surface size moved away from the
    //    swapchain's; a suboptimal result at the same size would otherwise recreate it every frame.
    [[nodiscard]] constexpr bool shouldRecreateSwapchain(SwapchainStatus status,
                                                         uint32_t surfaceWidth, uint32_t surfaceHeight,
                                                         uint32_t swapchainWidth, uint32_t swapchainHeight) noexcept
    {
        if (status == SwapchainStatus::Ok)
        {
            return false;
        }
        if (surfaceWidth == 0 || surfaceHeight == 0)
        {
            return false;
        }
        if (status == SwapchainStatus::OutOfDate)
        {
            return true;
        }
        constexpr uint32_t kUndefinedExtent = 0xFFFFFFFFu; // a literal: <windows.h> may define a max() macro
        if (surfaceWidth == kUndefinedExtent || surfaceHeight == kUndefinedExtent)
        {
            return false;
        }
        return surfaceWidth != swapchainWidth || surfaceHeight != swapchainHeight;
    }
}
