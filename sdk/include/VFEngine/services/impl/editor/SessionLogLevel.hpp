#pragma once
#include "print/LogEntry.hpp"
#include <optional>

namespace services
{
    // VK-1819: the log level the editor runs with: a level set for this session only (MCP logs_set_level), else the
    // saved preference. The session level is never written to the settings file.
    class SessionLogLevel
    {
    public:
        // A CHANGED preference ends the session level: the user picked a level. Every other settings save hands in
        // the preference it already had and must not end it.
        void setPreference(util::LogLevel level)
        {
            if (level != preference)
            {
                sessionLevel.reset();
            }
            preference = level;
        }

        // nullopt = back to the preference.
        void setSessionLevel(std::optional<util::LogLevel> level) { sessionLevel = level; }

        util::LogLevel effective() const { return sessionLevel.value_or(preference); }
        util::LogLevel preferenceLevel() const { return preference; }
        bool hasSessionLevel() const { return sessionLevel.has_value(); }

    private:
        util::LogLevel preference = util::LogLevel::Info; // util::minLogLevel's own default
        std::optional<util::LogLevel> sessionLevel;
    };
}
