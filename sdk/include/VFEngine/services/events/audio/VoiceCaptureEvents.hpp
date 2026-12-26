#pragma once

#include "../EventTypes.hpp"
#include <string_view>

namespace events::audio
{
    // VK-1818: who asked the audio thread to publish a row per voice (GetActiveVoicesQuery). The
    // capture runs while either one wants it.
    struct VoiceCaptureState
    {
        bool available = false;    // an audio device is open
        bool editorWindow = false; // the Audio Debug window (SetVoiceDebugEnabledCommand)
        bool agent = false;        // SetAgentVoiceCaptureCommand
    };

    struct GetVoiceCaptureStateQuery : ::events::IQuery<VoiceCaptureState>
    {
        std::string_view getName() const override { return "GetVoiceCaptureState"; }
    };

    // The agent's switch. False = no audio device is open, and nothing is stored.
    struct SetAgentVoiceCaptureCommand : ::events::ICommand<bool>
    {
        bool enabled = false;
        std::string_view getName() const override { return "SetAgentVoiceCapture"; }
    };
}
