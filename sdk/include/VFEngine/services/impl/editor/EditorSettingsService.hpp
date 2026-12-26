#pragma once
#include "../../events/EventDispatcher.hpp"
#include "config/EditorPreferences.hpp"
#include "EditorSettingsFile.hpp"
#include "SessionLogLevel.hpp"
#include <mutex>

namespace services
{
    class EditorSettingsService
    {
    private:
        config::EditorPreferences currentSettings;
        mutable std::mutex settingsMutex;
        mutable bool loaded = false;
        SessionLogLevel logLevel; // decides util::minLogLevel (VK-1819)
        EditorSettingsFile settingsFile;

    public:
        EditorSettingsService();
        ~EditorSettingsService() = default;

        void registerEventHandlers(::events::EventDispatcher& dispatcher);

    private:
        void ensureLoaded();
        void applyRuntimeSettings();
        // Separate from applyRuntimeSettings: the log level belongs to this class alone (the
        // preference, or a session level over it), but the Master bus is shared with scripts
        // and mix snapshots, so the preference may only assert onto it when the preference
        // itself changes.
        void applyGlobalMute();
        void save();
        void notifySettingsChanged();
        std::string getSettingsPath() const;
    };
}
