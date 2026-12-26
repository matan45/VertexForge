#pragma once

namespace core
{
    // VK-1819: answers events::render's validation events (services/events/render/ValidationEvents.hpp) for the MCP
    // validation_* tools from the Device's message log. Editor only.
    class ValidationDiagnosticsAdapter
    {
    public:
        ValidationDiagnosticsAdapter() = default;
        ~ValidationDiagnosticsAdapter();

        ValidationDiagnosticsAdapter(const ValidationDiagnosticsAdapter&) = delete;
        ValidationDiagnosticsAdapter& operator=(const ValidationDiagnosticsAdapter&) = delete;

        void init();    // registers the CQRS handlers
        void cleanUp(); // unregisters them

    private:
        bool handlersRegistered = false;
    };
}
