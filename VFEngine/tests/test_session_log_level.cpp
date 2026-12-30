#include <doctest.h>

#include "impl/editor/SessionLogLevel.hpp"

#include <optional>

// VK-1819: EditorSettingsService's decision which level util::minLogLevel gets. The service itself is not driven here:
// it reads and writes the user's settings file.

namespace
{
    using services::SessionLogLevel;
    using util::LogLevel;
}

TEST_SUITE("SessionLogLevel")
{
    TEST_CASE("a fresh one is Info, from the preference")
    {
        const SessionLogLevel level;
        CHECK(level.effective() == LogLevel::Info);
        CHECK(level.preferenceLevel() == LogLevel::Info);
        CHECK_FALSE(level.hasSessionLevel());
    }

    TEST_CASE("the preference applies while no session level is set")
    {
        SessionLogLevel level;
        level.setPreference(LogLevel::Error);
        CHECK(level.effective() == LogLevel::Error);
        CHECK(level.preferenceLevel() == LogLevel::Error);
        CHECK_FALSE(level.hasSessionLevel());
    }

    TEST_CASE("a session level survives a settings save that leaves the preference alone")
    {
        SessionLogLevel level;
        level.setSessionLevel(LogLevel::Debug);
        level.setPreference(LogLevel::Info); // any other setting was saved
        CHECK(level.effective() == LogLevel::Debug);
        CHECK(level.preferenceLevel() == LogLevel::Info);
        CHECK(level.hasSessionLevel());
    }

    TEST_CASE("a changed preference ends the session level")
    {
        SessionLogLevel level;
        level.setSessionLevel(LogLevel::Debug);
        level.setPreference(LogLevel::Warning);
        CHECK(level.effective() == LogLevel::Warning);
        CHECK(level.preferenceLevel() == LogLevel::Warning);
        CHECK_FALSE(level.hasSessionLevel());
    }

    TEST_CASE("an empty session level goes back to the preference")
    {
        SessionLogLevel level;
        level.setPreference(LogLevel::Warning);
        level.setSessionLevel(LogLevel::Trace);
        CHECK(level.effective() == LogLevel::Trace);

        level.setSessionLevel(std::nullopt);
        CHECK(level.effective() == LogLevel::Warning);
        CHECK_FALSE(level.hasSessionLevel());
    }

    TEST_CASE("a session level equal to the preference still counts as one")
    {
        SessionLogLevel level;
        level.setSessionLevel(LogLevel::Info);
        CHECK(level.effective() == LogLevel::Info);
        CHECK(level.hasSessionLevel());
    }
}
