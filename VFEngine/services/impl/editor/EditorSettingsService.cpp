#include "EditorSettingsService.hpp"
#include "../../events/editor/EditorSettingsEvents.hpp"
#include "../../events/editor/LogLevelEvents.hpp"
#include "../../events/audio/AudioBusEvents.hpp"
#include "print/Log.hpp"
#include <cstdlib>
#include <optional>
#include <utility>

namespace services
{
    namespace
    {
        std::optional<util::LogLevel> parsePreferenceLevel(const std::string& level)
        {
            if (level == "Trace") return util::LogLevel::Trace;
            if (level == "Debug") return util::LogLevel::Debug;
            if (level == "Info") return util::LogLevel::Info;
            if (level == "Warning") return util::LogLevel::Warning;
            if (level == "Error") return util::LogLevel::Error;
            return std::nullopt;
        }

        ::events::editor::LogLevelState logLevelState(const SessionLogLevel& logLevel)
        {
            ::events::editor::LogLevelState state;
            state.effective = logLevel.effective();
            state.preference = logLevel.preferenceLevel();
            state.sessionOverride = logLevel.hasSessionLevel();
            state.engineLogsEnabled = util::engineLogsEnabled;
            return state;
        }
    }

    EditorSettingsService::EditorSettingsService()
        : settingsFile(getSettingsPath())
    {
        currentSettings = config::EditorPreferences::createDefault();
    }

    void EditorSettingsService::registerEventHandlers(::events::EventDispatcher& dispatcher)
    {
        dispatcher.registerCommandHandler<::events::editor::SetEditorSettingsCommand>(
            [this](const ::events::editor::SetEditorSettingsCommand& cmd)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                // Captured AFTER ensureLoaded and BEFORE the assignment below: ensureLoaded
                // overwrites currentSettings from disk, so reading the old mute any earlier
                // compares against a value that is about to be thrown away.
                const bool wasMuted = currentSettings.audio.globalMuted;
                currentSettings = cmd.settings;
                applyRuntimeSettings();
                // Only when the PREFERENCE changed. The Master bus is shared — a mix
                // snapshot or a script may own its mute right now — so re-asserting a
                // value the user did not touch, every time an unrelated preference is
                // saved, silently un-mutes audio something else deliberately silenced.
                if (currentSettings.audio.globalMuted != wasMuted)
                    applyGlobalMute();
                save();
                notifySettingsChanged();
                return true;
            });

        dispatcher.registerCommandHandler<::events::editor::SetEditorAudioMutedCommand>(
            [this](const ::events::editor::SetEditorAudioMutedCommand& cmd)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                currentSettings.audio.globalMuted = cmd.muted;
                applyRuntimeSettings();
                // Unconditional, deliberately — this is the ONE command that is about the
                // mute, so the user pressing the toolbar toggle must always reach the bus.
                // EngineToolbar reads the LIVE bus to draw itself but writes the PREFERENCE,
                // so the two can legitimately disagree: if a script muted Master while the
                // preference already said muted, a change-gate here would make the unmute
                // button do nothing at all.
                applyGlobalMute();
                save();
                notifySettingsChanged();
                return true;
            });

        dispatcher.registerCommandHandler<::events::editor::SaveEditorSettingsCommand>(
            [this](const ::events::editor::SaveEditorSettingsCommand&)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                save();
                return true;
            });

        dispatcher.registerCommandHandler<::events::editor::ResetEditorSettingsCommand>(
            [this](const ::events::editor::ResetEditorSettingsCommand&)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                const bool wasMuted = currentSettings.audio.globalMuted;
                currentSettings = config::EditorPreferences::createDefault();
                // Also when the saved level already was the default: Reset means the default level.
                logLevel.setSessionLevel(std::nullopt);
                applyRuntimeSettings();
                // Same rule as SetEditorSettingsCommand: resetting preferences is not a
                // statement about a Master mute somebody else owns.
                if (currentSettings.audio.globalMuted != wasMuted)
                    applyGlobalMute();
                save();
                notifySettingsChanged();
                return true;
            });

        dispatcher.registerQueryHandler<::events::editor::GetEditorSettingsQuery>(
            [this](const ::events::editor::GetEditorSettingsQuery&)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                return currentSettings;
            });

        dispatcher.registerQueryHandler<::events::editor::GetEditorSettingsPathQuery>(
            [this](const ::events::editor::GetEditorSettingsPathQuery&)
            {
                return getSettingsPath();
            });

        // VK-1819: neither saves nor notifies, a session level is not a setting.
        dispatcher.registerCommandHandler<::events::editor::SetSessionLogLevelCommand>(
            [this](const ::events::editor::SetSessionLogLevelCommand& cmd)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                logLevel.setSessionLevel(cmd.level);
                util::minLogLevel = logLevel.effective();
                return logLevelState(logLevel);
            });

        dispatcher.registerQueryHandler<::events::editor::GetLogLevelStateQuery>(
            [this](const ::events::editor::GetLogLevelStateQuery&)
            {
                std::lock_guard<std::mutex> lock(settingsMutex);
                ensureLoaded();
                return logLevelState(logLevel);
            });

        // Audio handlers are registered before editor settings during bootstrap, so
        // applying persisted runtime preferences here is safe and does not depend on UI.
        std::lock_guard<std::mutex> lock(settingsMutex);
        ensureLoaded();
    }

    void EditorSettingsService::ensureLoaded()
    {
        if (loaded) return;
        loaded = true;

        using Outcome = EditorSettingsLoad::Outcome;
        EditorSettingsLoad result = settingsFile.load();
        currentSettings = std::move(result.settings);

        if (result.outcome == Outcome::Missing)
        {
            save();
        }
        else if (result.outcome == Outcome::Unreadable)
        {
            vfLogWarning("[EditorSettingsService] {}", result.problem);
        }
        else if (result.outcome == Outcome::Invalid)
        {
            vfLogError("[EditorSettingsService] {}", result.problem);
        }

        if (result.outcome != Outcome::Missing && settingsFile.savingBlocked())
        {
            vfLogError("[EditorSettingsService] Preferences are not saved in this session, so that '{}' stays as it is",
                       settingsFile.path().string());
        }

        // Startup is the one place the preference legitimately asserts onto the Master bus:
        // nothing else has had a chance to speak for it yet, so there is nothing to clobber.
        applyRuntimeSettings();
        applyGlobalMute();
    }

    void EditorSettingsService::applyRuntimeSettings()
    {
        // An unknown level in the file leaves the level as it is.
        if (const std::optional<util::LogLevel> level = parsePreferenceLevel(currentSettings.debug.logLevel))
        {
            logLevel.setPreference(*level);
        }
        util::minLogLevel = logLevel.effective();
    }

    void EditorSettingsService::applyGlobalMute()
    {
        ::events::audio::SetBusMutedCommand muteCommand;
        muteCommand.busName = "Master";
        muteCommand.muted = currentSettings.audio.globalMuted;
        ::events::EventDispatcher::instance().execute(muteCommand);
    }

    void EditorSettingsService::save()
    {
        if (const std::string problem = settingsFile.save(currentSettings); !problem.empty())
        {
            vfLogError("[EditorSettingsService] Failed to save settings: {}", problem);
        }
    }

    void EditorSettingsService::notifySettingsChanged()
    {
        ::events::editor::EditorSettingsChangedNotification notification;
        notification.settings = currentSettings;
        ::events::EventDispatcher::instance().publish(notification);
    }

    std::string EditorSettingsService::getSettingsPath() const
    {
        char* home = nullptr;
        size_t len = 0;
        _dupenv_s(&home, &len, "USERPROFILE");
        if (!home)
            _dupenv_s(&home, &len, "HOME");
        if (!home)
            return "";
        std::string result = std::string(home) + "/.vertexforge/editor_settings.json";
        free(home);
        return result;
    }
}
