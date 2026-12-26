#include "CoreTools.hpp"
#include "DiagnosticsToolSupport.hpp"
#include "EnvironmentToolSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/EventDispatcher.hpp"
#include "events/project/MainWindowEvents.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "events/render/ValidationEvents.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

// VK-1819: editor_window_get / editor_window_set and validation_get / validation_set. logs_set_level is in
// LogTools.cpp beside logs_read.
namespace mcp::tools
{
    namespace
    {
        constexpr std::chrono::milliseconds pollInterval{16};
        constexpr std::chrono::milliseconds viewportDeadline{5000};
        constexpr std::chrono::milliseconds mainThreadTimeout{5000};

        // Main thread only.
        diagnostics::WindowSnapshot readWindow()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            diagnostics::WindowSnapshot snapshot;
            snapshot.window = dispatcher.query(events::application::GetMainWindowStateQuery{});
            try
            {
                snapshot.viewport = dispatcher.query(events::postprocess::GetUpscaleStatusQuery{});
            }
            catch (const std::runtime_error&)
            {
                // No renderer: 'viewport' is null.
            }
            return snapshot;
        }

        std::string windowSummary(const diagnostics::WindowSnapshot& snapshot)
        {
            const services::MainWindowState& window = snapshot.window;
            if (window.minimized)
            {
                return "Editor window: minimized";
            }
            return "Editor window: " + std::to_string(window.width) + "x" + std::to_string(window.height) +
                (window.maximized ? ", maximized" : "");
        }

        void registerEditorWindowGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "editor_window_get";
            tool.title = "Editor window";
            tool.description =
                "Size and state of the editor's main window. width and height are physical framebuffer pixels, the "
                "unit editor_window_set takes (0 while minimized); contentScale is the monitor's DPI scale (logical "
                "size = pixels / contentScale). limits is what editor_window_set accepts on this monitor; a maximized "
                "window can be larger. The scene is rendered at the whole window's size (viewport.displayWidth x "
                "displayHeight), not at the Viewport panel's; renderWidth x renderHeight is smaller while an upscaler "
                "runs.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "editor_window_get");
                const diagnostics::WindowSnapshot snapshot = readWindow();
                return reply(diagnostics::windowToJson(snapshot), windowSummary(snapshot));
            };
            registry.add(std::move(tool));
        }

        void registerEditorWindowSet(ToolRegistry& registry, const ToolContext& context)
        {
            ToolDef tool;
            tool.name = "editor_window_set";
            tool.title = "Resize editor window";
            tool.description =
                "Resize the editor's main window ({width, height} in physical pixels; a maximized window is restored "
                "first) or maximize / restore it ({maximized}). Waits until the viewport has the new size, then "
                "returns {changed, previous, window}, where window is what editor_window_get reports. The window may "
                "be moved to stay on its monitor and may come to the front. Works in Play mode, for example to check "
                "a HUD at several resolutions. Refused while the window is minimized or a scene load is pending. Not "
                "undoable, not saved: the editor starts maximized.";
            tool.inputSchema = closedObject({
                {"width", {
                    {"type", "integer"}, {"minimum", services::minMainWindowWidth},
                    {"description", "Client width in physical pixels; pass height too. editor_window_get reports the "
                                    "largest size as limits."}
                }},
                {"height", {
                    {"type", "integer"}, {"minimum", services::minMainWindowHeight},
                    {"description", "Client height in physical pixels; pass width too."}
                }},
                {"maximized", schema::boolean("true = maximize, false = restore. Alone, without width and height.")}
            });
            tool.affinity = ThreadAffinity::Worker;
            tool.timeout = std::chrono::milliseconds(15000);
            tool.handler = [context](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"width", "height", "maximized"}, "editor_window_set");
                const events::application::SetMainWindowCommand command = diagnostics::parseWindowChange(args);

                auto change = std::make_shared<services::MainWindowChange>();
                const nlohmann::json blocker = context.runOnMain([command, change]() -> nlohmann::json
                {
                    if (const std::optional<std::string> loading = env::sceneLoadBlocker("resize the editor window"))
                    {
                        return *loading;
                    }
                    *change = events::EventDispatcher::instance().execute(command);
                    return nullptr;
                }, mainThreadTimeout);
                if (blocker.is_string())
                {
                    return ToolResult::error(blocker.get<std::string>());
                }
                if (std::optional<std::string> refusal = diagnostics::refusalOf(*change))
                {
                    return ToolResult::error(std::move(*refusal));
                }

                // The viewport follows in the next WindowState stage. Several queued tasks can run in one drain, so
                // the test is the size itself. A fresh slot per poll: a task that runs after its caller timed out
                // never writes into a later poll's slot.
                std::shared_ptr<diagnostics::WindowSnapshot> snapshot;
                const auto deadline = std::chrono::steady_clock::now() + viewportDeadline;
                while (true)
                {
                    snapshot = std::make_shared<diagnostics::WindowSnapshot>();
                    context.runOnMain([snapshot]() -> nlohmann::json
                    {
                        *snapshot = readWindow();
                        return nullptr;
                    }, mainThreadTimeout);

                    const services::MainWindowState& window = snapshot->window;
                    if (window.minimized)
                    {
                        return ToolResult::error("the editor window was minimized before the viewport had its new "
                                                 "size; restore it first");
                    }
                    if (!snapshot->viewport.has_value() || diagnostics::viewportFollowsWindow(*snapshot))
                    {
                        break;
                    }
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        return ToolResult::error(
                            "the window is " + std::to_string(window.width) + "x" + std::to_string(window.height) +
                            " but the viewport is still " + std::to_string(snapshot->viewport->displayWidth) + "x" +
                            std::to_string(snapshot->viewport->displayHeight));
                    }
                    std::this_thread::sleep_for(pollInterval);
                }

                const bool changed = change->status == services::MainWindowChange::Status::Applied;
                nlohmann::json out{
                    {"changed", changed},
                    {"previous", {
                        {"width", change->before.width},
                        {"height", change->before.height},
                        {"maximized", change->before.maximized}
                    }},
                    {"window", diagnostics::windowToJson(*snapshot)}
                };
                return reply(std::move(out), windowSummary(*snapshot) + (changed ? "" : " (unchanged)"));
            };
            registry.add(std::move(tool));
        }

        void registerValidationGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "validation_get";
            tool.title = "Vulkan validation messages";
            tool.description =
                "What the Vulkan validation layer reported this session, including the messages the engine drops as "
                "known Streamline artifacts, which logs_read never shows. A clean log is only a clean run when "
                "'suppressed' is explained too: several dropped VUIDs can also come from an engine mistake, so read "
                "each sample (the first message of its rule). The layer stops sending a message after about 10 "
                "repeats (limitReached:true), so counts are a minimum. active:false means nothing was checked.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "validation_get");
                const services::ValidationStatus status =
                    events::EventDispatcher::instance().query(events::render::GetValidationStatusQuery{});
                nlohmann::json out = diagnostics::validationToJson(status);

                std::string summary = diagnostics::validationNote(status);
                if (summary.empty())
                {
                    summary = "Validation: " + std::to_string(status.loggedErrors) + " errors and " +
                        std::to_string(status.loggedWarnings) + " warnings logged, " +
                        std::to_string(out["suppressedTotal"].get<uint64_t>()) + " messages suppressed";
                }
                return reply(std::move(out), std::move(summary));
            };
            registry.add(std::move(tool));
        }

        void registerValidationSet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "validation_set";
            tool.title = "Log suppressed validation messages";
            tool.description =
                "While logSuppressed is true, validation messages the engine normally drops are also written to the "
                "log, marked '(normally suppressed)'. Session only. It cannot bring back a message the layer already "
                "stopped repeating; validation_get keeps the first text of each.";
            tool.inputSchema = closedObject(
                {{"logSuppressed", schema::boolean("true = log them too, false = drop them (the default)")}},
                {"logSuppressed"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"logSuppressed"}, "validation_set");
                const bool enabled = ArgReader(args).requireBool("logSuppressed");

                auto& dispatcher = events::EventDispatcher::instance();
                const services::ValidationStatus status = dispatcher.query(events::render::GetValidationStatusQuery{});
                if (std::string note = diagnostics::validationNote(status); !note.empty())
                {
                    return ToolResult::error(std::move(note));
                }

                events::render::SetLogSuppressedValidationCommand command;
                command.enabled = enabled;
                const bool previous = dispatcher.execute(command);
                return reply({{"logSuppressed", enabled}, {"previous", previous}},
                             enabled ? "Suppressed validation messages are logged"
                                     : "Suppressed validation messages are dropped");
            };
            registry.add(std::move(tool));
        }
    }

    void registerDiagnosticsTools(ToolRegistry& registry, const ToolContext& context)
    {
        registerEditorWindowGet(registry);
        registerEditorWindowSet(registry, context);
        registerValidationGet(registry);
        registerValidationSet(registry);
    }
}
