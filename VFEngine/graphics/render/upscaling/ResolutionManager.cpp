#include "ResolutionManager.hpp"
#include "RenderResolutionMath.hpp"
#include <algorithm>

namespace render::upscaling
{
    void ResolutionManager::setDisplayResolution(uint32_t width, uint32_t height)
    {
        displayResolution = vk::Extent2D{width, height};
        recompute();
    }

    void ResolutionManager::setQualityMode(::postprocess::UpscaleQuality quality)
    {
        currentQuality = quality;
        recompute();
    }

    void ResolutionManager::setDynamicScale(float scale, float minScale)
    {
        // Guard against an inverted/out-of-range band, then clamp the requested scale into it.
        // maxScale is fixed at 1.0 (== the preset's nominal render size).
        float lo = std::clamp(minScale, 0.05f, 1.0f);
        dynamicScale = std::clamp(scale, lo, 1.0f);
        recompute();
    }

    void ResolutionManager::recompute()
    {
        scaleFactor = ::postprocess::UpscaleSettings::getScaleFactor(currentQuality);

        // VK-1531: fold the dynamic multiplier in. dynamicScale == 1.0f reproduces the previous
        // (display / scaleFactor) result exactly (IEEE x * 1.0f == x), so the non-adaptive path is
        // byte-identical. VK-1723: even sizes, clamped to the display (computeRenderAxis), so an odd
        // display axis at scale 1 renders at exactly the display size.
        renderResolution = vk::Extent2D{
            computeRenderAxis(displayResolution.width, dynamicScale, scaleFactor),
            computeRenderAxis(displayResolution.height, dynamicScale, scaleFactor)};
    }
}
