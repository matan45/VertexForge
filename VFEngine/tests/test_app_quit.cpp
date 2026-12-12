#include <doctest.h>

#include <events/EventDispatcher.hpp>
#include <events/project/ApplicationEvents.hpp>

#include <cctype>
#include <filesystem>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1834: RTSDemo's script library (App.mt, used by AutomatedMatchController) called _native_app_quit, which no
// engine registered, so the scripts project failed to build and Play could not start. The engine's script library
// now ships App.mt and the native exists. The native only records the request (scripts run on frame-task workers);
// the editor stops Play mode at the top of the next frame callback, and the Runtime closes the window after the frame
// and main() returns the code. The hosts need Vulkan and a window, so they are pinned as source text; the command is
// checked through the dispatcher.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("AppQuit")
{
    TEST_CASE("the engine's script library ships App::quit, which calls _native_app_quit")
    {
        const std::string code = compactSource("assets/scripts/lib/engine/App.mt");
        CHECK(code.find("publicclassApp{") != std::string::npos);
        CHECK(code.find("publicstaticfunctionquit(intexitCode):void{_native_app_quit(exitCode);}") != std::string::npos);
    }

    TEST_CASE("_native_app_quit is registered and only sends RequestAppQuitCommand")
    {
        const std::string api = compactSource("VFEngine/core/adapters/api/AppAPI.cpp");
        CHECK(api.find("registerNativeFunction(\"_native_app_quit\",") != std::string::npos);
        CHECK(api.find("events::application::RequestAppQuitCommandcmd;") != std::string::npos);
        CHECK(api.find("events::EventDispatcher::instance().execute(cmd);") != std::string::npos);

        const std::string registry = compactSource("VFEngine/core/adapters/scripting/NativeAPIRegistry.cpp");
        CHECK(registry.find("api::AppAPI::registerAPI(interpreter);") != std::string::npos);
    }

    TEST_CASE("RequestAppQuitCommand carries the exit code to the host's handler")
    {
        auto& dispatcher = events::EventDispatcher::instance();
        int received = -1;
        dispatcher.registerCommandHandler<events::application::RequestAppQuitCommand>(
            [&received](const events::application::RequestAppQuitCommand& cmd) { received = cmd.exitCode; });

        events::application::RequestAppQuitCommand defaults;
        CHECK(defaults.exitCode == 0);

        events::application::RequestAppQuitCommand cmd;
        cmd.exitCode = 3;
        dispatcher.execute(cmd);
        CHECK(received == 3);

        dispatcher.unregisterCommandHandler<events::application::RequestAppQuitCommand>();
    }

    TEST_CASE("the editor records App::quit and stops Play at the top of the next frame, before the MCP drain")
    {
        const std::string code = compactSource("VFEngine/editor/handlers/EditorHandler.cpp");

        // The handler only records (it runs on the script's frame-task worker).
        CHECK(code.find("registerCommandHandler<events::application::RequestAppQuitCommand>(") != std::string::npos);
        CHECK(code.find("appQuitRequested.store(true,std::memory_order_release);") != std::string::npos);
        CHECK(code.find("unregisterCommandHandler<events::application::RequestAppQuitCommand>();") != std::string::npos);

        const size_t callback = code.find("bootstrap->setFrameCallback([this](){");
        const size_t apply = code.find("if(appQuitRequested.exchange(false,std::memory_order_acquire))");
        const size_t drain = code.find("mcpHost->drain();");
        REQUIRE(callback != std::string::npos);
        REQUIRE(apply != std::string::npos);
        REQUIRE(drain != std::string::npos);
        CHECK(callback < apply);
        CHECK(apply < drain);

        // It stops Play mode; it never closes the editor.
        const size_t stop = code.find("stopCmd.mode=services::EditorMode::Edit;", apply);
        CHECK(stop != std::string::npos);
        CHECK(stop < drain);
    }

    TEST_CASE("the Runtime closes the game after the frame and main() returns the App::quit code")
    {
        const std::string code = compactSource("VFEngine/runtime/handlers/RuntimeHandler.cpp");
        CHECK(code.find("registerCommandHandler<events::application::RequestAppQuitCommand>(") != std::string::npos);
        CHECK(code.find("unregisterCommandHandler<events::application::RequestAppQuitCommand>();") != std::string::npos);

        const size_t execute = code.find("frameTaskGraph->execute();if(appQuitRequested.exchange(false,"
                                         "std::memory_order_acquire)){exitCode=appQuitExitCode.load(");
        CHECK(execute != std::string::npos);
        const size_t close = code.find("events::application::CloseCommandcloseCmd;", execute);
        CHECK(close != std::string::npos);

        const std::string main = compactSource("VFEngine/runtime/run/Main.cpp");
        CHECK(main.find("returnruntime.getExitCode();") != std::string::npos);
    }
}
