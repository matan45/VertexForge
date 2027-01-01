#pragma once
#include "../EventTypes.hpp"
#include "postprocess/UpscaleResults.hpp"
#include "postprocess/UpscaleSupport.hpp"

#include <string_view>

namespace events::postprocess
{
    // VK-1821: why DLSS, Frame Generation or Reflex is unsupported; GetUpscaleStatusQuery only says that it is.
    // Answered by core::PostProcessAdapter in the Editor only. Fixed once the device exists.
    struct GetUpscaleSupportQuery : IQuery<::postprocess::UpscaleSupport>
    {
        std::string_view getName() const override { return "GetUpscaleSupport"; }
    };

    // VK-1986: the Streamline result that stopped a supported feature, and whether the GPU memory is over its budget.
    // Answered by core::PostProcessAdapter in the Editor only, at any time; the answer can change every frame.
    struct GetUpscaleResultsQuery : IQuery<::postprocess::UpscaleResults>
    {
        std::string_view getName() const override { return "GetUpscaleResults"; }
    };
}
