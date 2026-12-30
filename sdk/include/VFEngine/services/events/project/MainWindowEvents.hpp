#pragma once
#include "../EventTypes.hpp"
#include "../../data/MainWindowData.hpp"
#include <cstdint>
#include <optional>
#include <utility>

// VK-1819: the state and size of the main window, read from the window system at the time of the call.
namespace events::application
{
    // Main thread only.
    struct GetMainWindowStateQuery : IQuery<services::MainWindowState>
    {
        std::string_view getName() const override { return "GetMainWindowState"; }
    };

    // Sets the client size (a maximized window is restored first) or maximizes / restores; size wins when both are
    // given. The window changes at once, the swapchain and the viewport in the next WindowState stage.
    // Main thread, and only while the render thread is idle and no frame task runs: before the frame graph
    // executes, as in the MCP drain. Never from a frame task.
    struct SetMainWindowCommand : ICommand<services::MainWindowChange>
    {
        std::optional<std::pair<uint32_t, uint32_t>> size;
        std::optional<bool> maximized;

        std::string_view getName() const override { return "SetMainWindow"; }
    };
}
