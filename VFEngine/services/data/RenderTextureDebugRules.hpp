#pragma once

#include "DTOs.hpp"
#include <span>

// VK-1818: what a render texture's debug row means, shared by the RTT Debug window and MCP's
// rtt_debug_get.
namespace services::rttdebug
{
    // More EveryFrame textures than this are worth a warning: each one draws the whole scene again.
    inline constexpr int everyFrameSoftBudget = 3;

    inline int countEveryFrame(std::span<const RenderTextureDebugInfo> infos)
    {
        int count = 0;
        for (const RenderTextureDebugInfo& info : infos)
        {
            if (info.enabled && info.updateMode == 0)
                ++count;
        }
        return count;
    }

    // "rendered" = drawn in the last frame, "idle" = shows an earlier frame, "pending" = never drawn.
    inline const char* stateName(const RenderTextureDebugInfo& info)
    {
        if (!info.enabled)
            return "disabled";
        if (info.submittedLastFrame)
            return "rendered";
        return info.hasRendered ? "idle" : "pending";
    }
}
