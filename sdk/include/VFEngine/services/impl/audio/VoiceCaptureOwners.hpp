#pragma once

#include <optional>

namespace services
{
    // VK-1818: the audio thread has one capture switch, and the Audio Debug window and the AI agent
    // each own a vote. Without the votes, one of them switching off would empty the other's list.
    struct VoiceCaptureOwners
    {
        bool editorWindow = false;
        bool agent = false;

        bool any() const { return editorWindow || agent; }

        // Sets one vote. Returns the switch's new value when it changed.
        std::optional<bool> set(bool VoiceCaptureOwners::* owner, bool enabled)
        {
            const bool before = any();
            this->*owner = enabled;
            return any() == before ? std::nullopt : std::optional<bool>(any());
        }
    };
}
