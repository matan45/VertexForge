#pragma once

namespace services
{
    class ScriptInterpreter;
}

namespace core::api
{
    // VK-1834: application lifetime natives (lib/engine/App.mt).
    class AppAPI
    {
    public:
        static void registerAPI(services::ScriptInterpreter* interpreter);
    };
}
