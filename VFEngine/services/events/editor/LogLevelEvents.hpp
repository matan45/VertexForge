#pragma once
#include "../EventTypes.hpp"
#include "print/LogEntry.hpp"
#include <optional>

// VK-1819: the minimum log level of Editor.exe (util::minLogLevel). EditorSettingsService owns it. Subsystem DLLs
// have their own copy, which none of this reaches.
namespace events::editor
{
    struct LogLevelState
    {
        util::LogLevel effective = util::LogLevel::Info;
        util::LogLevel preference = util::LogLevel::Info; // saved in Preferences
        bool sessionOverride = false;                     // effective comes from SetSessionLogLevelCommand
        bool engineLogsEnabled = true; // false in Release: engine lines below Error are dropped at every level
    };

    // For this session only, never saved. Empty = back to the preference. It also ends when the user changes the
    // level in Preferences or resets them.
    struct SetSessionLogLevelCommand : ICommand<LogLevelState>
    {
        std::optional<util::LogLevel> level;

        std::string_view getName() const override { return "SetSessionLogLevel"; }
    };

    struct GetLogLevelStateQuery : IQuery<LogLevelState>
    {
        std::string_view getName() const override { return "GetLogLevelState"; }
    };
}
