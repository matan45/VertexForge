#pragma once

#include "../../../utilities/postprocess/PostProcessTypes.hpp"
#include <cstdint>
#include <optional>

// VK-1804: which Reflex mode the engine asks Streamline for, and whether it has to ask again.
// Header-only, pure and free of Streamline and Vulkan so the CPU-only Tests project pins it
// (test_reflex_request_gate.cpp). UpscaleManager (applyReflexSettings, onSwapchainCreated) is the only user.
namespace render::upscaling
{
    // What applyReflexSettings sends to Streamline, reduced to the three modes that exist.
    enum class ReflexRequest : uint8_t
    {
        Off,
        On,
        OnBoost
    };

    // A disabled Reflex is Off whatever its mode says. An enabled one is OnBoost only for
    // ReflexMode::OnBoost and On for every other mode, the mapping applyReflexSettings always used.
    [[nodiscard]] constexpr ReflexRequest reflexRequestFor(const ::postprocess::ReflexSettings& settings) noexcept
    {
        if (!settings.enabled)
        {
            return ReflexRequest::Off;
        }
        return settings.mode == ::postprocess::ReflexMode::OnBoost ? ReflexRequest::OnBoost : ReflexRequest::On;
    }

    // Remembers the last request Streamline accepted. Every full post-process apply ends in
    // applyReflexSettings whether Reflex changed or not, and each call used to reach
    // slReflexSetOptions and write an INFO log line. With the gate only a request that differs from
    // the accepted one is sent. A refused request is never remembered as accepted, so the next
    // apply sends it again, but its failure is logged only once.
    //
    // VK-1831: with VK_NV_low_latency2 (Streamline 2.14) the Reflex mode lives on the swapchain:
    // Streamline sends it to the swapchain it tracks only from slReflexSetOptions and never re-applies
    // it to a new one. So every new swapchain needs the accepted mode again: markSwapchainReplaced
    // lets the next request through even when it equals the accepted one, and the success of that
    // re-send is not logged (the mode did not change).
    class ReflexRequestGate
    {
    public:
        // False only when the request equals the last one Streamline accepted and no swapchain was
        // created since.
        [[nodiscard]] bool shouldSend(ReflexRequest request) const noexcept
        {
            if (swapchainReplaced)
            {
                return true;
            }
            return !(accepted.has_value() && *accepted == request);
        }

        // Stores the outcome of a request that was sent and consumes a pending swapchain mark. Returns
        // whether the caller should log it: after a success unless it re-sent the accepted request for
        // a new swapchain, and after a failure only when it is not the failure logged last.
        bool record(ReflexRequest request, bool ok) noexcept
        {
            const bool resent = swapchainReplaced && accepted.has_value() && *accepted == request;
            swapchainReplaced = false;

            if (ok)
            {
                accepted = request;
                failed.reset();
                return !resent;
            }

            accepted.reset();
            const bool repeatedFailure = failed.has_value() && *failed == request;
            failed = request;
            return !repeatedFailure;
        }

        // VK-1831: a new swapchain exists, which holds no Reflex mode yet. The next request is sent
        // whatever was accepted before; record() consumes the mark.
        void markSwapchainReplaced() noexcept
        {
            swapchainReplaced = true;
        }

        // Forgets everything: the next request is sent, and its outcome is logged.
        void reset() noexcept
        {
            accepted.reset();
            failed.reset();
            swapchainReplaced = false;
        }

    private:
        std::optional<ReflexRequest> accepted; // the last request Streamline accepted
        std::optional<ReflexRequest> failed;   // the last request Streamline refused
        bool swapchainReplaced = false;        // a swapchain was created since the last record()
    };
}
