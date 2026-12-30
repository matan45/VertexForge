#include <doctest.h>

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/DiagnosticsToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/LogLevelEvents.hpp"
#include "events/project/MainWindowEvents.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "events/render/ValidationEvents.hpp"
#include "events/scene/SceneSettingsEvents.hpp"
#include "impl/editor/SessionLogLevel.hpp"
#include "launch/StreamlineLog.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// VK-1819: logs_set_level, editor_window_get / _set, validation_get / _set and editor_get_info's log members, over fake
// engine handlers.

namespace
{
    using events::application::GetMainWindowStateQuery;
    using events::application::SetMainWindowCommand;
    using nlohmann::json;
    using services::MainWindowChange;
    using services::MainWindowState;

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    struct Fixture
    {
        DispatcherScope dispatcherScope;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        // Log level
        services::SessionLogLevel logLevel;
        bool engineLogsEnabled = true;
        std::vector<std::optional<util::LogLevel>> sentLevels;

        // Window. The viewport takes the window's size when it was asked for `viewportDelay` times after a change.
        MainWindowState window;
        services::UpscaleStatus viewport;
        int viewportDelay = 0;
        int viewportReads = 0;
        bool sceneLoading = false;
        std::vector<SetMainWindowCommand> windowCommands;
        std::function<MainWindowChange(const SetMainWindowCommand&)> changeWindow;
        std::function<void()> onViewportRead = [] {};

        // Validation
        services::ValidationStatus validation;
        int suppressedSwitches = 0;

        explicit Fixture(bool withRenderer = true)
        {
            window.width = 2560;
            window.height = 1369;
            window.contentScale = 1.5f;
            window.maximized = true;
            window.focused = true;
            window.minWidth = 640;
            window.minHeight = 360;
            window.maxWidth = 2538;
            window.maxHeight = 1353;
            viewport.displayWidth = 2560;
            viewport.displayHeight = 1369;
            viewport.renderWidth = 1707;
            viewport.renderHeight = 913;

            changeWindow = [this](const SetMainWindowCommand& command)
            {
                MainWindowChange change;
                change.status = MainWindowChange::Status::Applied;
                change.before = window;
                if (command.size.has_value())
                {
                    window.width = command.size->first;
                    window.height = command.size->second;
                    window.maximized = false;
                }
                else
                {
                    window.maximized = *command.maximized;
                }
                change.after = window;
                return change;
            };

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.registerQueryHandler<events::editor::GetLogLevelStateQuery>(
                [this](const events::editor::GetLogLevelStateQuery&) { return logState(); });
            dispatcher.registerCommandHandler<events::editor::SetSessionLogLevelCommand>(
                [this](const events::editor::SetSessionLogLevelCommand& command)
                {
                    sentLevels.push_back(command.level);
                    logLevel.setSessionLevel(command.level);
                    return logState();
                });
            dispatcher.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
                [this](const events::scene::IsSceneLoadPendingQuery&) { return sceneLoading; });
            dispatcher.registerQueryHandler<GetMainWindowStateQuery>(
                [this](const GetMainWindowStateQuery&) { return window; });
            dispatcher.registerCommandHandler<SetMainWindowCommand>(
                [this](const SetMainWindowCommand& command)
                {
                    windowCommands.push_back(command);
                    return changeWindow(command);
                });
            if (withRenderer)
            {
                dispatcher.registerQueryHandler<events::postprocess::GetUpscaleStatusQuery>(
                    [this](const events::postprocess::GetUpscaleStatusQuery&)
                    {
                        ++viewportReads;
                        onViewportRead();
                        if (viewportReads > viewportDelay)
                        {
                            viewport.displayWidth = window.width;
                            viewport.displayHeight = window.height;
                        }
                        return viewport;
                    });
            }
            dispatcher.registerQueryHandler<events::render::GetValidationStatusQuery>(
                [this](const events::render::GetValidationStatusQuery&) { return validation; });
            dispatcher.registerCommandHandler<events::render::SetLogSuppressedValidationCommand>(
                [this](const events::render::SetLogSuppressedValidationCommand& command)
                {
                    ++suppressedSwitches;
                    return std::exchange(validation.logSuppressed, command.enabled);
                });

            const mcp::tools::ToolContext context{queue};
            mcp::tools::registerDiagnosticsTools(registry, context);
            mcp::tools::registerLogTools(registry, context);
        }

        events::editor::LogLevelState logState() const
        {
            events::editor::LogLevelState state;
            state.effective = logLevel.effective();
            state.preference = logLevel.preferenceLevel();
            state.sessionOverride = logLevel.hasSessionLevel();
            state.engineLogsEnabled = engineLogsEnabled;
            return state;
        }

        const mcp::ToolDef& tool(const std::string& name) const
        {
            const auto found = registry.find(name);
            REQUIRE_MESSAGE(found != nullptr, "missing tool " << name);
            return *found;
        }

        // The test thread is the editor main thread: a Main tool runs on it, a Worker tool's runOnMain tasks are
        // drained on it.
        mcp::ToolResult call(const std::string& name, const json& args)
        {
            const mcp::ToolDef& def = tool(name);
            if (def.affinity == mcp::ThreadAffinity::Main)
            {
                return def.handler(args);
            }
            auto future = std::async(std::launch::async, [&def, args]() { return def.handler(args); });
            while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
            {
                queue.drain(std::chrono::milliseconds(8));
            }
            return future.get();
        }

        json ok(const std::string& name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            REQUIRE_MESSAGE(!result.isError, result.text);
            return result.structured;
        }

        std::string refused(const std::string& name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            REQUIRE(result.isError);
            return result.text;
        }
    };

    bool contains(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }

    services::SuppressedValidationRule suppressedRule(std::string rule, uint64_t count, bool limitReached)
    {
        services::SuppressedValidationRule out;
        out.rule = std::move(rule);
        out.kind = "vuid";
        out.reason = "why";
        out.count = count;
        out.limitReached = limitReached;
        out.sample = count > 0 ? "first text" : "";
        return out;
    }
}

TEST_SUITE("MCP diagnostics tools")
{
    TEST_CASE("the tools, their threads and their read-only hints")
    {
        Fixture f;
        mcp::ToolRegistry diagnostics;
        mcp::tools::registerDiagnosticsTools(diagnostics, mcp::tools::ToolContext{f.queue});
        CHECK(diagnostics.size() == 4);

        struct Expected
        {
            const char* name;
            mcp::ThreadAffinity affinity;
            bool readOnly;
        };
        for (const Expected& expected : {Expected{"editor_window_get", mcp::ThreadAffinity::Main, true},
                                         Expected{"editor_window_set", mcp::ThreadAffinity::Worker, false},
                                         Expected{"validation_get", mcp::ThreadAffinity::Main, true},
                                         Expected{"validation_set", mcp::ThreadAffinity::Main, false},
                                         Expected{"logs_set_level", mcp::ThreadAffinity::Main, false}})
        {
            const std::string name = expected.name;
            CAPTURE(name);
            const mcp::ToolDef& def = f.tool(name);
            CHECK(def.affinity == expected.affinity);
            CHECK(def.readOnly == expected.readOnly);
            CHECK_FALSE(def.destructive);
            CHECK(def.inputSchema["additionalProperties"] == false);
            CHECK_THROWS_AS(f.call(name, {{"surprise", 1}}), mcp::ArgError);
        }
        CHECK(f.windowCommands.empty());
        CHECK(f.sentLevels.empty());
    }

    // ---- logs_set_level

    TEST_CASE("logs_set_level sets a session level and reports the one before")
    {
        Fixture f;
        const json out = f.ok("logs_set_level", {{"level", "DEBUG"}}); // enums ignore case
        CHECK(out["level"] == "debug");
        CHECK(out["previousLevel"] == "info");
        CHECK(out["preferenceLevel"] == "info");
        CHECK(out["sessionOverride"] == true);
        CHECK(out["warnings"].empty());
        REQUIRE(f.sentLevels.size() == 1);
        REQUIRE(f.sentLevels[0].has_value());
        CHECK(*f.sentLevels[0] == util::LogLevel::Debug);
    }

    TEST_CASE("logs_set_level 'preference' sends an empty level")
    {
        Fixture f;
        f.logLevel.setPreference(util::LogLevel::Warning);
        f.logLevel.setSessionLevel(util::LogLevel::Trace);

        const json out = f.ok("logs_set_level", {{"level", "preference"}});
        CHECK(out["level"] == "warning");
        CHECK(out["previousLevel"] == "trace");
        CHECK(out["preferenceLevel"] == "warning");
        CHECK(out["sessionOverride"] == false);
        REQUIRE(f.sentLevels.size() == 1);
        CHECK_FALSE(f.sentLevels[0].has_value());
    }

    TEST_CASE("logs_set_level refuses an unknown or missing level and changes nothing")
    {
        Fixture f;
        CHECK_THROWS_AS(f.call("logs_set_level", {{"level", "loud"}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("logs_set_level", {{"level", 1}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("logs_set_level", json::object()), mcp::ArgError);
        CHECK(f.sentLevels.empty());
    }

    TEST_CASE("logs_set_level warns in a Release editor")
    {
        Fixture f;
        f.engineLogsEnabled = false;
        const json out = f.ok("logs_set_level", {{"level", "trace"}});
        REQUIRE(out["warnings"].size() == 1);
        CHECK(contains(out["warnings"][0].get<std::string>(), "Release editor"));
    }

    // ---- editor_window_get / editor_window_set

    TEST_CASE("editor_window_get reports the window, its limits and the viewport")
    {
        Fixture f;
        const json out = f.ok("editor_window_get", json::object());
        const json expected = {
            {"width", 2560}, {"height", 1369}, {"contentScale", 1.5}, {"maximized", true}, {"minimized", false},
            {"focused", true},
            {"limits", {{"minWidth", 640}, {"minHeight", 360}, {"maxWidth", 2538}, {"maxHeight", 1353}}},
            {"viewport", {{"displayWidth", 2560}, {"displayHeight", 1369}, {"renderWidth", 1707},
                          {"renderHeight", 913}}}
        };
        CHECK(out == expected);
    }

    TEST_CASE("without a renderer 'viewport' is null and a resize does not wait for one")
    {
        Fixture f(false);
        CHECK(f.ok("editor_window_get", json::object())["viewport"].is_null());

        const json out = f.ok("editor_window_set", {{"width", 1280}, {"height", 720}});
        CHECK(out["changed"] == true);
        CHECK(out["window"]["width"] == 1280);
        CHECK(out["window"]["viewport"].is_null());
    }

    TEST_CASE("editor_window_set takes exactly one of its two forms")
    {
        Fixture f;
        for (const json& args : {json::object(), json{{"width", 1280}}, json{{"height", 720}},
                                 json{{"width", 1280}, {"maximized", true}},
                                 json{{"width", 1280}, {"height", 720}, {"maximized", false}}})
        {
            CAPTURE(args.dump());
            CHECK_THROWS_WITH_AS(f.call("editor_window_set", args), "pass either width and height, or maximized",
                                 mcp::ArgError);
        }
        CHECK_THROWS_WITH_AS(f.call("editor_window_set", {{"width", 639}, {"height", 720}}),
                             "argument 'width' must be at least 640 (got 639)", mcp::ArgError);
        CHECK_THROWS_WITH_AS(f.call("editor_window_set", {{"width", 1280}, {"height", 359}}),
                             "argument 'height' must be at least 360 (got 359)", mcp::ArgError);
        CHECK_THROWS_AS(f.call("editor_window_set", {{"width", "1280"}, {"height", 720}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("editor_window_set", {{"maximized", 1}}), mcp::ArgError);
        CHECK(f.windowCommands.empty());

        // The upper limit is the monitor's, so a huge size reaches the command, clamped to its type.
        const SetMainWindowCommand huge =
            mcp::tools::diagnostics::parseWindowChange({{"width", int64_t{5000000000}}, {"height", 720}});
        REQUIRE(huge.size.has_value());
        CHECK(huge.size->first == (std::numeric_limits<uint32_t>::max)());
        CHECK(huge.size->second == 720);
        CHECK_FALSE(huge.maximized.has_value());
    }

    TEST_CASE("editor_window_set waits until the viewport has the window's size")
    {
        Fixture f;
        f.viewportDelay = 3;
        const json out = f.ok("editor_window_set", {{"width", 1280}, {"height", 720}});
        CHECK(f.viewportReads == 4); // three old sizes, then the new one
        CHECK(out["changed"] == true);
        CHECK(out["previous"] == json{{"width", 2560}, {"height", 1369}, {"maximized", true}});
        CHECK(out["window"]["width"] == 1280);
        CHECK(out["window"]["height"] == 720);
        CHECK(out["window"]["maximized"] == false);
        CHECK(out["window"]["viewport"]["displayWidth"] == 1280);
        CHECK(out["window"]["viewport"]["displayHeight"] == 720);

        REQUIRE(f.windowCommands.size() == 1);
        REQUIRE(f.windowCommands[0].size.has_value());
        CHECK(f.windowCommands[0].size->first == 1280);
        CHECK(f.windowCommands[0].size->second == 720);
        CHECK_FALSE(f.windowCommands[0].maximized.has_value());
    }

    TEST_CASE("editor_window_set with maximized sends only that")
    {
        Fixture f;
        const json out = f.ok("editor_window_set", {{"maximized", false}});
        CHECK(out["changed"] == true);
        CHECK(out["window"]["maximized"] == false);
        REQUIRE(f.windowCommands.size() == 1);
        CHECK_FALSE(f.windowCommands[0].size.has_value());
        REQUIRE(f.windowCommands[0].maximized.has_value());
        CHECK_FALSE(*f.windowCommands[0].maximized);
    }

    TEST_CASE("editor_window_set reports a window that already was so")
    {
        Fixture f;
        f.changeWindow = [&f](const SetMainWindowCommand&)
        {
            MainWindowChange change;
            change.status = MainWindowChange::Status::Unchanged;
            change.before = f.window;
            change.after = f.window;
            return change;
        };
        const json out = f.ok("editor_window_set", {{"maximized", true}});
        CHECK(out["changed"] == false);
        CHECK(out["window"]["width"] == 2560);
    }

    TEST_CASE("editor_window_set explains why it refuses")
    {
        Fixture f;
        MainWindowChange refusal;
        refusal.before = f.window;
        refusal.after = f.window;
        f.changeWindow = [&refusal](const SetMainWindowCommand&) { return refusal; };

        refusal.status = MainWindowChange::Status::Minimized;
        CHECK(f.refused("editor_window_set", {{"maximized", true}}) ==
              "the editor window is minimized; restore it first");

        refusal.status = MainWindowChange::Status::OutOfRange;
        CHECK(f.refused("editor_window_set", {{"width", 4000}, {"height", 720}}) ==
              "the size must be between 640x360 and 2538x1353 on this monitor (use maximized:true for the largest "
              "window)");
        CHECK(f.viewportReads == 0);
    }

    TEST_CASE("editor_window_set leaves the window alone while a scene loads")
    {
        Fixture f;
        f.sceneLoading = true;
        const std::string error = f.refused("editor_window_set", {{"width", 1280}, {"height", 720}});
        CHECK(contains(error, "Cannot resize the editor window while a scene load is in progress"));
        CHECK(f.windowCommands.empty());
        CHECK(f.window.width == 2560);
    }

    TEST_CASE("editor_window_set stops waiting when the window is minimized meanwhile")
    {
        Fixture f;
        f.viewportDelay = 1000;
        f.onViewportRead = [&f]()
        {
            if (f.viewportReads == 2)
            {
                f.window.minimized = true;
                f.window.width = 0;
                f.window.height = 0;
            }
        };
        const std::string error = f.refused("editor_window_set", {{"width", 1280}, {"height", 720}});
        CHECK(contains(error, "minimized before the viewport"));
    }

    // ---- validation_get / validation_set

    TEST_CASE("validation_get lists only the rules that dropped something")
    {
        Fixture f;
        f.validation.compiledIn = true;
        f.validation.active = true;
        f.validation.loggedErrors = 1;
        f.validation.loggedWarnings = 2;
        f.validation.suppressed = {suppressedRule("VUID-a", 10, true), suppressedRule("VUID-b", 0, false),
                                   suppressedRule("VUID-c", 3, false)};

        const json out = f.ok("validation_get", json::object());
        CHECK(out["compiledIn"] == true);
        CHECK(out["active"] == true);
        CHECK(out["note"] == "");
        CHECK(out["logged"] == json{{"errors", 1}, {"warnings", 2}});
        CHECK(out["suppressedTotal"] == 13);
        CHECK(out["logSuppressed"] == false);
        REQUIRE(out["suppressed"].size() == 2);
        CHECK(out["suppressed"][0] == json{{"rule", "VUID-a"}, {"kind", "vuid"}, {"reason", "why"}, {"count", 10},
                                           {"limitReached", true}, {"sample", "first text"}});
        CHECK(out["suppressed"][1]["rule"] == "VUID-c");
        CHECK(out["suppressed"][1]["limitReached"] == false);
    }

    TEST_CASE("validation tools say why there are no messages")
    {
        Fixture f; // a Release editor: compiledIn and active are false
        const std::string release = "Validation is compiled out of Release builds; use a Debug or Development editor.";
        CHECK(f.ok("validation_get", json::object())["note"] == release);
        CHECK(f.refused("validation_set", {{"logSuppressed", true}}) == release);

        f.validation.compiledIn = true;
        const std::string noMessenger =
            "The validation layer is not installed or the debug messenger could not be created; see logs_read.";
        CHECK(f.ok("validation_get", json::object())["note"] == noMessenger);
        CHECK(f.refused("validation_set", {{"logSuppressed", true}}) == noMessenger);
        CHECK(f.suppressedSwitches == 0);
    }

    TEST_CASE("validation_set switches and returns the previous value")
    {
        Fixture f;
        f.validation.compiledIn = true;
        f.validation.active = true;
        CHECK(f.ok("validation_set", {{"logSuppressed", true}}) == json{{"logSuppressed", true}, {"previous", false}});
        CHECK(f.validation.logSuppressed);
        CHECK(f.ok("validation_set", {{"logSuppressed", false}}) == json{{"logSuppressed", false}, {"previous", true}});
        CHECK_FALSE(f.validation.logSuppressed);
        CHECK_THROWS_AS(f.call("validation_set", json::object()), mcp::ArgError);
        CHECK(f.suppressedSwitches == 2);
    }

    // ---- editor_get_info

    TEST_CASE("editor_get_info reports the log level and Streamline's log")
    {
        struct RestoreStreamlineLevel
        {
            launch::StreamlineLogLevel before = launch::streamlineLogLevel();
            ~RestoreStreamlineLevel() { launch::setStreamlineLogLevel(before); }
        } restore;

        Fixture f;
        mcp::tools::registerEditorTools(f.registry, mcp::tools::ToolContext{f.queue});

        launch::setStreamlineLogLevel(launch::StreamlineLogLevel::Off);
        json out = f.ok("editor_get_info", json::object());
        CHECK(out["log"] == json{{"level", "info"}, {"sessionOverride", false}});
        CHECK(out["streamlineLog"]["requested"] == "off");
        const uint64_t messages = out["streamlineLog"]["messages"].get<uint64_t>();

        launch::setStreamlineLogLevel(launch::StreamlineLogLevel::Verbose);
        launch::countStreamlineLogMessage();
        f.logLevel.setSessionLevel(util::LogLevel::Trace);
        out = f.ok("editor_get_info", json::object());
        CHECK(out["log"] == json{{"level", "trace"}, {"sessionOverride", true}});
        CHECK(out["streamlineLog"]["requested"] == "verbose");
        CHECK(out["streamlineLog"]["messages"] == messages + 1);

        // No settings service: only its own field is blank.
        events::EventDispatcher::instance().clear();
        CHECK(f.ok("editor_get_info", json::object())["log"].is_null());
    }
}
