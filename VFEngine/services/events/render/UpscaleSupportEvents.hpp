#pragma once
#include "../EventTypes.hpp"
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
}
