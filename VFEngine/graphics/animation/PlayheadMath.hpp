#pragma once

#include "resource/Types.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

// The clock rules every animation playhead shares: state machines, direct clips, the evaluator and the pose key.
namespace animation
{
    [[nodiscard]] inline float clipTicksPerSecond(const resource::AnimationData& clip)
    {
        return clip.ticksPerSecond > 0.0f ? clip.ticksPerSecond : 24.0f;
    }

    [[nodiscard]] inline float clipSeconds(const resource::AnimationData& clip)
    {
        return clip.duration / clipTicksPerSecond(clip);
    }

    // The tick a clip is sampled at. The end of the clip is its last key, not frame 0 again (VK-1879); the tolerance
    // absorbs the rounding of a held time on its way from seconds to ticks.
    [[nodiscard]] inline float wrapClipTicks(float ticks, float duration)
    {
        if (!(duration > 0.0f))
            return ticks;
        if (ticks >= 0.0f && ticks <= duration * 1.00001f)
            return std::min(ticks, duration);
        return std::fmod(ticks, duration);
    }

    // The fraction of the period a playhead has played: 1 only at its very end, where a one-shot holds.
    [[nodiscard]] inline float normalizedPlayhead(float time, float period)
    {
        if (!(period > 0.0f))
            return 0.0f;
        return time <= period ? time / period : std::fmod(time / period, 1.0f);
    }

    // Brings an advanced time back into the period and returns how often it wrapped. A one-shot stops at the end.
    inline uint32_t foldPlayhead(float& time, float period, bool loop)
    {
        if (!(period > 0.0f) || time < period)
            return 0;
        if (!loop)
        {
            time = period;
            return 0;
        }

        const float rest = std::fmod(time, period);
        const float wraps = std::round((time - rest) / period);
        time = rest;
        return static_cast<uint32_t>(std::clamp(wraps, 1.0f, 1000000.0f));
    }
}
