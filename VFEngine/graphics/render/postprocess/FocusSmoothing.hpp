#pragma once

#include <cmath>

namespace render::postprocess
{
    // A longer gap is not a focus pull (the effect was off, or the frame stalled): the focus snaps to its target.
    inline constexpr float maxFocusStepSeconds = 1.0f;

    // VK-1674: moves the depth-of-field focus toward its target over REAL seconds. A focus pull is a camera effect: it
    // takes the same time in slow motion and in a frozen game. Exponential, so the steps compose at any frame rate.
    // Header-only and Vulkan-free for test_focus_smoothing.
    [[nodiscard]] inline float stepFocusDistance(float current, float target, float smoothing, float seconds) noexcept
    {
        // The negated comparisons also catch NaN.
        if (!std::isfinite(current) || !(seconds < maxFocusStepSeconds))
            return target;
        if (!(seconds > 0.0f))
            return current;
        return current + (target - current) * (1.0f - std::exp(-smoothing * seconds));
    }
}
