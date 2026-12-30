#include <doctest.h>

#include "impl/audio/VoiceCaptureOwners.hpp"

// VK-1818: the audio thread's one voice-capture switch follows two votes, the Audio Debug window's and the agent's.
TEST_SUITE("VoiceCaptureOwners")
{
    using services::VoiceCaptureOwners;

    TEST_CASE("the switch changes with the first vote on and the last vote off")
    {
        VoiceCaptureOwners owners;
        CHECK_FALSE(owners.any());

        const std::optional<bool> windowOn = owners.set(&VoiceCaptureOwners::editorWindow, true);
        REQUIRE(windowOn.has_value());
        CHECK(*windowOn);

        CHECK_FALSE(owners.set(&VoiceCaptureOwners::agent, true).has_value());

        // Closing the window must not empty the agent's list.
        CHECK_FALSE(owners.set(&VoiceCaptureOwners::editorWindow, false).has_value());
        CHECK(owners.any());
        CHECK(owners.agent);

        const std::optional<bool> agentOff = owners.set(&VoiceCaptureOwners::agent, false);
        REQUIRE(agentOff.has_value());
        CHECK_FALSE(*agentOff);
        CHECK_FALSE(owners.any());
    }

    TEST_CASE("a vote repeated changes nothing")
    {
        VoiceCaptureOwners owners;
        CHECK_FALSE(owners.set(&VoiceCaptureOwners::agent, false).has_value());
        CHECK(owners.set(&VoiceCaptureOwners::agent, true).has_value());
        CHECK_FALSE(owners.set(&VoiceCaptureOwners::agent, true).has_value());
        CHECK(owners.agent);
        CHECK_FALSE(owners.editorWindow);
    }
}
