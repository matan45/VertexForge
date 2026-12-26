#pragma once
#include "../EventTypes.hpp"
#include "postprocess/PostProcessTypes.hpp"
#include "postprocess/WeatherPostProcessState.hpp"
#include "../../providers/render/IPostProcessProvider.hpp"

namespace events::postprocess
{
    struct ApplyPostProcessSettingsCommand : ICommand<>
    {
        ::postprocess::PostProcessSettings settings;

        std::string_view getName() const override { return "ApplyPostProcessSettings"; }
    };

    // VK-1804: the Weather service's per-frame write. It carries only the values weather drives
    // (fog density and colour, rain droplets); the renderer patches its live settings with them
    // and leaves the upscaler, frame generation and Reflex alone, which the full
    // ApplyPostProcessSettingsCommand re-applies on every call.
    struct ApplyWeatherPostProcessCommand : ICommand<>
    {
        ::postprocess::WeatherPostProcessState state;

        std::string_view getName() const override { return "ApplyWeatherPostProcess"; }
    };

    struct GetPostProcessSettingsQuery : IQuery<::postprocess::PostProcessSettings>
    {
        std::string_view getName() const override { return "GetPostProcessSettings"; }
    };

    struct SetPostProcessEnabledCommand : ICommand<>
    {
        bool enabled;

        std::string_view getName() const override { return "SetPostProcessEnabled"; }
    };

    struct GetPostProcessEnabledQuery : IQuery<bool>
    {
        std::string_view getName() const override { return "GetPostProcessEnabled"; }
    };

    struct GetUpscaleStatusQuery : IQuery<services::UpscaleStatus>
    {
        std::string_view getName() const override { return "GetUpscaleStatus"; }
    };
}
