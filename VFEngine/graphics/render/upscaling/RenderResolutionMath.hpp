#pragma once

#include <algorithm>
#include <cstdint>

// Pure render-size rule of ResolutionManager. Header-only and free of Vulkan so the Tests project
// pins it (test_render_resolution_math.cpp).
namespace render::upscaling
{
    // One axis of the internal render size: display * dynamicScale / qualityScaleFactor, made even
    // (several upscalers prefer even sizes) but NEVER larger than the display. VK-1723: rounding up
    // alone turned an odd display axis at scale 1 (DLAA / Native) into one row more than the display
    // (2560x1459 rendered at 2560x1460), which the upscaler then shrank by a row. At scale 1 the
    // render size is therefore exactly the display size, odd or not.
    [[nodiscard]] inline uint32_t computeRenderAxis(uint32_t displayAxis, float dynamicScale, float scaleFactor)
    {
        const float dyn = std::clamp(dynamicScale, 0.05f, 1.0f);
        const float factor = scaleFactor > 0.0f ? scaleFactor : 1.0f;
        uint32_t axis = std::max(1u, static_cast<uint32_t>(static_cast<float>(displayAxis) * dyn / factor));
        axis = (axis + 1u) & ~1u;
        return std::min(axis, std::max(1u, displayAxis));
    }
}
