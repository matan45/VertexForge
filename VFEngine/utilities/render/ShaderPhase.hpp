#pragma once

#include <cmath>
#include <optional>

// VK-1935: what a shader scrolls or sways is a phase that the CPU integrates and wraps at the period of the shader
// term. time * speed is no phase: when the speed changes, the product jumps by the whole clock.
namespace render
{
    // Seconds the shader clock moved since the last call. 0 on the first call, on a second call in the same frame,
    // while the game is paused, and when Stop sets the clock back.
    class ShaderClockStep
    {
    private:
        std::optional<double> last;

    public:
        double advance(double shaderTime)
        {
            const double step = last ? shaderTime - *last : 0.0;
            last = shaderTime;
            return step > 0.0 ? step : 0.0;
        }
    };

    // phase in [0, period)
    [[nodiscard]] inline double wrapPhase(double phase, double period)
    {
        const double rest = std::fmod(phase, period);
        return rest < 0.0 ? rest + period : rest;
    }

    // Adds a step to a phase, so a changed speed changes its rate, never its value. A step that is not finite is
    // dropped: a sum would keep it for ever.
    [[nodiscard]] inline double advancePhase(double phase, double step, double period)
    {
        return std::isfinite(step) ? wrapPhase(phase + step, period) : phase;
    }

    inline constexpr double windSwayPeriod = 62.83185307179586; // 20 pi: sin(p) and sin(1.3 p)
    inline constexpr double windGustPeriod = 1.0;               // turns
    inline constexpr double windTurbulencePeriod = 256.0;       // cells, WIND_NOISE_CELLS in wind_common.glsl
    inline constexpr double fogNoisePeriod = 5.0;               // volumetric_inject.glsl scales it by 0.6, 0.2, 0.4
    inline constexpr double simplexScrollPeriod = 144.5;        // the same shift on all axes, octaves 1, 2, 4, 8

    struct WindPhases
    {
        double sway = 0.0;       // rad
        double gust = 0.0;       // turns
        double turbulence = 0.0; // cells

        void advance(double seconds, double speed, double gustFrequency)
        {
            sway = advancePhase(sway, seconds * speed, windSwayPeriod);
            gust = advancePhase(gust, seconds * gustFrequency, windGustPeriod);
            turbulence = advancePhase(turbulence, seconds * speed * 0.3, windTurbulencePeriod);
        }
    };
}
