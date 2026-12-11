#pragma once
#include "PostProcessTypes.hpp"
#include <array>

namespace postprocess
{
    // VK-1804: the post-process values the Weather service drives, and nothing else. Weather used to
    // read the whole PostProcessSettings, change these fields and apply the whole struct again on
    // every frame, which also re-ran the upscaler, frame generation and Reflex. It now sends only
    // this state (events::postprocess::ApplyWeatherPostProcessCommand) and the renderer patches its
    // live settings with it. Header-only and pure so the CPU-only Tests project pins the field list
    // (test_weather_post_process_state).
    //
    // The defaults are the defaults of VolumetricFogSettings and RainDropletsSettings, so a default
    // state equals weatherStateOf(PostProcessSettings{}); the test fails when they drift apart.
    struct WeatherPostProcessState
    {
        float fogUniformDensity = 0.02f;                  // VolumetricFogSettings::uniformDensity
        float fogHeightDensity = 0.05f;                   // VolumetricFogSettings::heightFogDensity
        std::array<float, 3> fogColor{0.8f, 0.85f, 0.9f}; // VolumetricFogSettings::fogColor
        bool rainDropletsEnabled = false;                 // RainDropletsSettings::enabled
        float rainDropletsIntensity = 0.0f;               // RainDropletsSettings::intensity

        bool operator==(const WeatherPostProcessState&) const = default;
    };

    // The weather-driven values a PostProcessSettings holds right now.
    [[nodiscard]] inline WeatherPostProcessState weatherStateOf(const PostProcessSettings& settings)
    {
        WeatherPostProcessState state;
        state.fogUniformDensity = settings.volumetricFog.uniformDensity;
        state.fogHeightDensity = settings.volumetricFog.heightFogDensity;
        state.fogColor = {settings.volumetricFog.fogColor[0],
                          settings.volumetricFog.fogColor[1],
                          settings.volumetricFog.fogColor[2]};
        state.rainDropletsEnabled = settings.rainDroplets.enabled;
        state.rainDropletsIntensity = settings.rainDroplets.intensity;
        return state;
    }

    // Writes exactly the weather-driven values into settings and leaves every other field alone.
    // Returns true when at least one of them differed. The comparison is exact on purpose: the
    // caller skips the renderer work only when the settings already hold these very values, so a
    // slow weather transition is never held back by a tolerance.
    inline bool applyWeatherState(PostProcessSettings& settings, const WeatherPostProcessState& state)
    {
        if (weatherStateOf(settings) == state)
        {
            return false;
        }

        settings.volumetricFog.uniformDensity = state.fogUniformDensity;
        settings.volumetricFog.heightFogDensity = state.fogHeightDensity;
        settings.volumetricFog.fogColor[0] = state.fogColor[0];
        settings.volumetricFog.fogColor[1] = state.fogColor[1];
        settings.volumetricFog.fogColor[2] = state.fogColor[2];
        settings.rainDroplets.enabled = state.rainDropletsEnabled;
        settings.rainDroplets.intensity = state.rainDropletsIntensity;
        return true;
    }
}
