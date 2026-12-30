#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// VK-1821: why DLSS Super Resolution, DLSS Frame Generation, Reflex or Ray Reconstruction cannot run on this machine.
// Filled once at startup by render::upscaling::UpscaleManager, carried by events::postprocess::GetUpscaleSupportQuery,
// read by the MCP render-settings tools and the editor's Post Process window. Free of Streamline and Vulkan. The flags
// themselves stay in services::UpscaleStatus, which is exported to plugins and must not grow for this.
namespace postprocess
{
    enum class UpscaleUnsupportedReason : uint8_t
    {
        None, // the feature can be used
        StreamlineUnavailable,
        ValidationWrapsHandles, // VK-1827
        HardwareSchedulingOff,
        DriverOutOfDate,
        OSOutOfDate,
        AdapterNotSupported,
        NotLoaded,
        Other
    };

    struct UpscaleFeatureSupport
    {
        UpscaleUnsupportedReason reason = UpscaleUnsupportedReason::StreamlineUnavailable;
        std::string streamlineResult; // what Streamline answered, e.g. "ErrorOSDisabledHWS"; empty = never asked
    };

    struct UpscaleSupport
    {
        UpscaleFeatureSupport superResolution;
        UpscaleFeatureSupport frameGeneration;
        UpscaleFeatureSupport reflex;
        UpscaleFeatureSupport rayReconstruction;
    };

    // usable: the engine's final flag. queryFailure: Streamline's answer (None = it said yes). When Streamline said
    // yes and the feature is still off, the engine switched it off, which only the VK-1827 guard does.
    [[nodiscard]] inline UpscaleFeatureSupport upscaleFeatureSupport(bool usable, UpscaleUnsupportedReason queryFailure,
                                                                     std::string_view streamlineResult)
    {
        if (usable)
        {
            return {UpscaleUnsupportedReason::None, std::string(streamlineResult)};
        }
        if (queryFailure == UpscaleUnsupportedReason::None)
        {
            return {UpscaleUnsupportedReason::ValidationWrapsHandles, std::string(streamlineResult)};
        }
        return {queryFailure, std::string(streamlineResult)};
    }

    // The reason as the end of a sentence ("Reflex is not available: <text>"); "" for None.
    [[nodiscard]] inline std::string upscaleUnsupportedText(const UpscaleFeatureSupport& feature)
    {
        const std::string answer =
            feature.streamlineResult.empty() ? std::string() : " (Streamline: " + feature.streamlineResult + ")";
        switch (feature.reason)
        {
        case UpscaleUnsupportedReason::None:
            return {};
        case UpscaleUnsupportedReason::StreamlineUnavailable:
            return "NVIDIA Streamline did not start";
        case UpscaleUnsupportedReason::ValidationWrapsHandles:
            return "the Vulkan validation layer wraps handles, which NVIDIA's low-latency path cannot use; turn off "
                   "Handle Wrapping (unique_handles) in vkconfig, vk_layer_settings.txt or the environment and "
                   "restart, or use a Release build";
        case UpscaleUnsupportedReason::HardwareSchedulingOff:
            return "Windows hardware-accelerated GPU scheduling is off; turn it on in the Windows graphics settings and "
                   "restart the PC" + answer;
        case UpscaleUnsupportedReason::DriverOutOfDate:
            return "the NVIDIA driver is too old" + answer;
        case UpscaleUnsupportedReason::OSOutOfDate:
            return "this Windows version is too old" + answer;
        case UpscaleUnsupportedReason::AdapterNotSupported:
            return "this GPU does not support it" + answer;
        case UpscaleUnsupportedReason::NotLoaded:
            return "its Streamline plugin did not load" + answer;
        case UpscaleUnsupportedReason::Other:
            return feature.streamlineResult.empty() ? std::string("Streamline refused it without a known reason")
                                                    : "Streamline answered " + feature.streamlineResult;
        }
        return {};
    }
}
