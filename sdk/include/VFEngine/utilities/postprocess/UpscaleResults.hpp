#pragma once

#include <string>
#include <string_view>

// VK-1986: what Streamline answered to the engine's last requests for the features it supports (UpscaleSupport.hpp says
// why one is not supported). Filled by render::upscaling::UpscaleManager, carried by
// events::postprocess::GetUpscaleResultsQuery, read by the MCP render-settings tools and the editor's Post Process
// window.
namespace postprocess
{
    struct UpscaleResults
    {
        // The result that stopped the feature, e.g. "ErrorMissingInputParameter"; empty while none did.
        std::string superResolution;
        std::string rayReconstruction;
        std::string frameGeneration;
        std::string reflex;
        // The last upscaled frame was made, but this process holds more video memory than its budget.
        bool overVideoMemoryBudget = false;
    };

    // The end of a sentence, shared by the log, the tools and the Post Process window.
    inline constexpr std::string_view overVideoMemoryBudgetText =
        "the GPU memory is over its budget, so frames can stutter (Streamline: WarnOutOfVRAM)";
}
