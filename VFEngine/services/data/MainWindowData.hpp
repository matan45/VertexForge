#pragma once
#include <cstdint>

namespace services
{
    // VK-1819: the smallest size SetMainWindowCommand accepts. Zero is what breaks the renderer; this keeps the
    // editor's panels and the DLSS input sizes usable.
    inline constexpr uint32_t minMainWindowWidth = 640;
    inline constexpr uint32_t minMainWindowHeight = 360;

    // VK-1819: the main window. Every size is the client area in physical framebuffer pixels.
    struct MainWindowState
    {
        uint32_t width = 0; // 0 while minimized
        uint32_t height = 0;
        float contentScale = 1.0f; // of the monitor: 1.5 = 150 %
        bool maximized = false;
        bool minimized = false;
        bool focused = false;
        // What SetMainWindowCommand accepts on the monitor the window is on (the primary one while minimized).
        uint32_t minWidth = 0;
        uint32_t minHeight = 0;
        uint32_t maxWidth = 0;
        uint32_t maxHeight = 0;
    };

    struct MainWindowChange
    {
        enum class Status : uint8_t
        {
            Applied,
            Unchanged,  // it already was so
            Minimized,  // refused: restoring the window is the user's decision
            OutOfRange  // refused: outside before.minWidth .. before.maxHeight
        };

        Status status = Status::Unchanged;
        MainWindowState before;
        MainWindowState after;
    };
}
