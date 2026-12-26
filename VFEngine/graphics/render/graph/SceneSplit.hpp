#pragma once

#include "RenderGraphTypes.hpp"
#include <cstddef>
#include <cstdint>
#include <span>

namespace render::graph
{
    struct SplitPass
    {
        HookSegment segment = HookSegment::Scene;
        bool culled = false;
    };

    inline constexpr size_t noSceneEnd = SIZE_MAX;

    // VK-1905: the last executed pass that may read what the async compute queue writes, as an index into the sorted
    // passes. The next frame's compute work waits only for the commands up to it.
    inline size_t findSceneEnd(std::span<const SplitPass> sorted)
    {
        size_t end = noSceneEnd;
        for (size_t i = 0; i < sorted.size(); ++i)
        {
            if (!sorted[i].culled && sorted[i].segment <= HookSegment::PostScene) end = i;
        }
        return end;
    }
}
