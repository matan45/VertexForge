#pragma once

#include "../../../utilities/postprocess/PostProcessTypes.hpp"
#include <cstdint>

// VK-1810: what a full post-process apply (OffScreenController::applyPostProcessSettings) does with DLSS Frame
// Generation, and which Reflex mode it then asks for. Header-only, pure and free of Streamline and Vulkan so the
// CPU-only Tests project pins it (test_frame_gen_decision.cpp).
namespace render::upscaling
{
    // Keep: nothing to send. Apply: send the user's Frame Generation settings. SwitchOff: send the off request.
    enum class FrameGenAction : uint8_t
    {
        Keep,
        Apply,
        SwitchOff
    };

    // Frame Generation runs only on top of DLSS Super Resolution. The user's checkbox (requested) is kept as their
    // intent, so turning upscaling off switches Frame Generation off and turning it back on switches it on again.
    // Before VK-1810 the off request was sent only when the checkbox itself was cleared, so with upscaling off and
    // the checkbox still set Streamline kept DLSS-G on, with no DLSS frame to generate from.
    [[nodiscard]] constexpr FrameGenAction frameGenActionFor(bool requested, bool dlssSRActive,
                                                             bool frameGenActive) noexcept
    {
        if (requested && dlssSRActive)
        {
            return FrameGenAction::Apply;
        }
        return frameGenActive ? FrameGenAction::SwitchOff : FrameGenAction::Keep;
    }

    // DLSS Frame Generation requires Reflex, so Reflex is forced On while Frame Generation is active and the user
    // left it off. Otherwise the user's own Reflex setting applies.
    [[nodiscard]] constexpr ::postprocess::ReflexSettings effectiveReflexFor(const ::postprocess::ReflexSettings& user,
                                                                             bool frameGenActive) noexcept
    {
        if (frameGenActive && !user.enabled)
        {
            ::postprocess::ReflexSettings forced{};
            forced.enabled = true;
            forced.mode = ::postprocess::ReflexMode::On;
            return forced;
        }
        return user;
    }
}
