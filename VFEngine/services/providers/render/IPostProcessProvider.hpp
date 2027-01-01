#pragma once
#include "postprocess/PostProcessTypes.hpp"
#include "postprocess/WeatherPostProcessState.hpp"
#include <cstdint>

namespace services
{
    struct UpscaleStatus
    {
        bool streamlineAvailable = false;
        bool dlssSupported = false;
        postprocess::UpscaleMode activeMode = postprocess::UpscaleMode::Off;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;
        bool dlssGSupported = false;
        bool frameGenActive = false;
        bool dlssRRSupported = false;   // DLSS-D Ray Reconstruction available (VK-1245)
        bool dlssRRActive = false;      // Ray Reconstruction currently driving the upscaler
        bool dlssRRFallback = false;    // RR selected but fell back (GetUpscaleResultsQuery names the result)
        bool reflexSupported = false;
        bool reflexActive = false;
        postprocess::ReflexMode reflexMode = postprocess::ReflexMode::Off;
        bool latencyValid = false;
        uint32_t gpuFrameTimeUs = 0;
        uint32_t totalLatencyUs = 0;
    };

    // Whether Streamline refused a requested Frame Generation. Without DLSS the engine does not ask for it, so what
    // GetUpscaleResultsQuery still holds is an old answer (VK-1986).
    inline bool frameGenRefused(const UpscaleStatus& status, bool requested)
    {
        return requested && status.dlssGSupported && status.activeMode != postprocess::UpscaleMode::Off &&
            !status.frameGenActive;
    }

    class IPostProcessProvider
    {
    public:
        virtual ~IPostProcessProvider() = default;

        virtual void applyPostProcessSettings(const postprocess::PostProcessSettings& settings) = 0;
        virtual postprocess::PostProcessSettings getPostProcessSettings() const = 0;
        virtual void setPostProcessEnabled(bool enabled) = 0;
        virtual bool isPostProcessEnabled() const = 0;
        virtual UpscaleStatus getUpscaleStatus() const = 0;
        // VK-1804: patches only the values the Weather service drives into the live settings.
        // Unlike applyPostProcessSettings it never touches the upscaler, frame generation or Reflex.
        virtual void applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state) = 0;
    };
}
