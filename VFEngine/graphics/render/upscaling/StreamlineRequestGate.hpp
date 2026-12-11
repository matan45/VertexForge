#pragma once

#include "../../../utilities/postprocess/PostProcessTypes.hpp"
#include <algorithm>
#include <cstdint>
#include <optional>

// VK-1808: what UpscaleManager last handed slDLSSSetOptions and slDLSSGSetOptions, so the resize path
// re-sends only what a size change made stale. Header-only, pure and free of Streamline and Vulkan so the
// CPU-only Tests project pins it (test_streamline_request_gate.cpp). The callers never overlap: the main
// thread and the render thread take turns (FrameSynchronizer), and the resize path waits for the render
// thread first, so there is no locking here.
namespace render::upscaling
{
    // slDLSSSetOptions reduced to what varies between calls. HDR colour, the engine exposure and preset K
    // are the same in every call (makeDLSSOptions).
    struct DLSSRequest
    {
        ::postprocess::UpscaleQuality quality = ::postprocess::UpscaleQuality::Quality;
        uint32_t outputWidth = 0;
        uint32_t outputHeight = 0;

        friend constexpr bool operator==(const DLSSRequest&, const DLSSRequest&) = default;
    };

    // slDLSSGSetOptions as UpscaleManager fills it: the colour size is the swap chain's (display), the
    // depth and motion-vector size is the render size.
    struct DLSSGRequest
    {
        bool enabled = false;
        uint32_t numFramesToGenerate = 1;
        uint32_t numBackBuffers = 0;
        uint32_t colorWidth = 0;
        uint32_t colorHeight = 0;
        uint32_t mvecDepthWidth = 0;
        uint32_t mvecDepthHeight = 0;

        friend constexpr bool operator==(const DLSSGRequest&, const DLSSGRequest&) = default;
    };

    // The frame count is clamped to 1..3 (2x to 4x), the range applyFrameGenSettings always sent.
    [[nodiscard]] constexpr DLSSGRequest dlssGRequestFor(const ::postprocess::FrameGenSettings& settings,
                                                         uint32_t backBufferCount,
                                                         uint32_t displayWidth, uint32_t displayHeight,
                                                         uint32_t renderWidth, uint32_t renderHeight) noexcept
    {
        DLSSGRequest request{};
        request.enabled = settings.enabled;
        request.numFramesToGenerate = std::clamp(settings.numFramesToGenerate, 1u, 3u);
        request.numBackBuffers = backBufferCount;
        request.colorWidth = displayWidth;
        request.colorHeight = displayHeight;
        request.mvecDepthWidth = renderWidth;
        request.mvecDepthHeight = renderHeight;
        return request;
    }

    // Remembers the last request Streamline accepted, with the contract of ReflexRequestGate (VK-1804).
    // shouldSend is false only for the request Streamline already holds. A refused request is never
    // remembered as accepted, so it is sent again next time, but its failure is logged only once.
    template <typename Request>
    class StreamlineRequestGate
    {
    public:
        // False only when the request equals the last one Streamline accepted.
        [[nodiscard]] bool shouldSend(const Request& request) const noexcept
        {
            return !(accepted.has_value() && *accepted == request);
        }

        // Stores the outcome of a request that was sent. Returns whether the caller should log it:
        // always after a success, and after a failure only when it is not the failure logged last.
        bool record(const Request& request, bool ok) noexcept
        {
            if (ok)
            {
                accepted = request;
                failed.reset();
                return true;
            }

            accepted.reset();
            const bool repeatedFailure = failed.has_value() && *failed == request;
            failed = request;
            return !repeatedFailure;
        }

        // Forgets everything: the next request is sent, and its outcome is logged.
        void reset() noexcept
        {
            accepted.reset();
            failed.reset();
        }

    private:
        std::optional<Request> accepted; // the last request Streamline accepted
        std::optional<Request> failed;   // the last request Streamline refused
    };
}
