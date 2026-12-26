#pragma once

#include "data/MainWindowData.hpp"
#include "data/ValidationData.hpp"
#include "events/project/MainWindowEvents.hpp"
#include "providers/render/IPostProcessProvider.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

// VK-1819: the argument rules and the JSON of the editor window and validation tools (DiagnosticsTools.cpp). Nothing
// here dispatches.
namespace mcp::tools::diagnostics
{
    // editor_window_set's arguments. Throws ArgError unless they are exactly one of its two forms.
    events::application::SetMainWindowCommand parseWindowChange(const nlohmann::json& args);

    struct WindowSnapshot
    {
        services::MainWindowState window;
        std::optional<services::UpscaleStatus> viewport; // empty: nothing renders the scene
    };

    // The editor_window_get reply.
    nlohmann::json windowToJson(const WindowSnapshot& snapshot);

    // The scene is rendered at the window's present size.
    bool viewportFollowsWindow(const WindowSnapshot& snapshot);

    // Why SetMainWindowCommand did nothing, or nullopt when it did not refuse.
    std::optional<std::string> refusalOf(const services::MainWindowChange& change);

    // Why there are no validation messages; "" while the layer reports to the engine.
    std::string validationNote(const services::ValidationStatus& status);

    // The validation_get reply.
    nlohmann::json validationToJson(const services::ValidationStatus& status);
}
