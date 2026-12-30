#pragma once

#include <algorithm>
#include <cstdint>

namespace render
{
    // The frame time a standalone game would have, estimated from an editor frame (VK-1367): the frame without the
    // editor-only ImGuiDraw task, and never shorter than the monitor's refresh interval while VSync paces presentation.
    // The status bar and the profiler_get tool share it, so they report the same thing.
    inline float viewportFrameMs(float frameMs, float imguiDrawMs, bool vsync, uint32_t refreshHz)
    {
        const float withoutEditorMs = std::max(0.0f, frameMs - imguiDrawMs);
        if (vsync && refreshHz > 0)
        {
            return std::max(withoutEditorMs, 1000.0f / static_cast<float>(refreshHz));
        }
        return withoutEditorMs;
    }
}
