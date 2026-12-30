#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

// VK-1819: where a window of a wanted size goes on its monitor. Pure (no GLFW), so Tests covers it. Every rectangle is
// in the desktop's physical pixels, as GLFW reports them on Windows for a per-monitor DPI aware process.
namespace window::placement
{
    struct Rect
    {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
    };

    // The title bar and borders around the client area.
    struct FrameInsets
    {
        int left = 0;
        int top = 0;
        int right = 0;
        int bottom = 0;
    };

    // Client sizes, both ends included.
    struct SizeLimits
    {
        int minWidth = 0;
        int minHeight = 0;
        int maxWidth = 0;
        int maxHeight = 0;
    };

    inline constexpr int minContentWidth = 640;
    inline constexpr int minContentHeight = 360;

    // The largest client area whose frame still fits the work area. A minimum above the maximum is lowered to it.
    constexpr SizeLimits contentLimits(const Rect& workArea, const FrameInsets& frame)
    {
        SizeLimits limits;
        limits.maxWidth = (std::max)(workArea.width - frame.left - frame.right, 0);
        limits.maxHeight = (std::max)(workArea.height - frame.top - frame.bottom, 0);
        limits.minWidth = (std::min)(minContentWidth, limits.maxWidth);
        limits.minHeight = (std::min)(minContentHeight, limits.maxHeight);
        return limits;
    }

    constexpr bool withinLimits(int width, int height, const SizeLimits& limits)
    {
        return width >= limits.minWidth && width <= limits.maxWidth && height >= limits.minHeight &&
            height <= limits.maxHeight;
    }

    // `content` moved, never resized, so that its frame lies inside the work area. When it cannot fit, the top-left
    // edge wins: the title bar stays reachable.
    constexpr Rect keepInside(Rect content, const FrameInsets& frame, const Rect& workArea)
    {
        const int maxX = workArea.x + workArea.width - frame.right - content.width;
        const int maxY = workArea.y + workArea.height - frame.bottom - content.height;
        content.x = (std::max)((std::min)(content.x, maxX), workArea.x + frame.left);
        content.y = (std::max)((std::min)(content.y, maxY), workArea.y + frame.top);
        return content;
    }

    // The index of the work area `rect` covers most; 0 when it touches none (a minimized window) or none is given.
    constexpr std::size_t mostOverlapping(const Rect& rect, std::span<const Rect> workAreas)
    {
        std::size_t best = 0;
        std::int64_t bestArea = 0;
        for (std::size_t i = 0; i < workAreas.size(); ++i)
        {
            const Rect& area = workAreas[i];
            const std::int64_t width =
                (std::min)(rect.x + rect.width, area.x + area.width) - (std::max)(rect.x, area.x);
            const std::int64_t height =
                (std::min)(rect.y + rect.height, area.y + area.height) - (std::max)(rect.y, area.y);
            if (width <= 0 || height <= 0)
            {
                continue;
            }
            if (width * height > bestArea)
            {
                bestArea = width * height;
                best = i;
            }
        }
        return best;
    }
}
