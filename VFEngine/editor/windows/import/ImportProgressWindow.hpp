#pragma once
#include "imguiHandler/ImguiWindow.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include <string>
#include <mutex>
#include <atomic>

namespace windows
{
    class ImportProgressWindow : public controllers::imguiHandler::ImguiWindow
    {
    public:
        ImportProgressWindow();
        ~ImportProgressWindow() override;

        void draw() override;

    private:
        std::atomic<bool> showWindow{false};
        std::atomic<float> currentProgress{0.0f};
        std::string currentFile; // while importing; then what became of the import
        mutable std::mutex fileMutex;
        bool cancelling = false; // the button was pressed and the imports have not ended yet

        events::SubscriptionToken startToken;
        events::SubscriptionToken progressToken;
        events::SubscriptionToken completeToken;
    };
}
