// mType headers must come first to avoid Windows macro conflicts
#include <services/ScriptInterpreter.hpp>
#include <environment/NativeContext.hpp>
#include <span>

#include "AppAPI.hpp"
#include "NativeHelpers.hpp"
#include "../../../services/events/EventDispatcher.hpp"
#include "../../../services/events/project/ApplicationEvents.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace core::api
{
    void AppAPI::registerAPI(services::ScriptInterpreter* interpreter)
    {
        // _native_app_quit(int exitCode) -> void
        // VK-1834: only records the request (scripts run on frame-task workers). The host acts once the frame has
        // finished: the editor stops Play mode, the Runtime closes the window and main() returns exitCode. The rest of
        // this frame's scripts still run.
        interpreter->registerNativeFunction("_native_app_quit",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value {
                const int64_t requested = args.empty() ? 0 : extractInt64(args[0], "App.quit");
                events::application::RequestAppQuitCommand cmd;
                cmd.exitCode = static_cast<int>(std::clamp<int64_t>(requested,
                    (std::numeric_limits<int>::min)(), (std::numeric_limits<int>::max)()));
                events::EventDispatcher::instance().execute(cmd);
                return value::Value(std::monostate{});
            }});
    }
}
