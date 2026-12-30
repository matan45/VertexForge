#include <doctest.h>

#include <render/ShaderPhase.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/noise.hpp>

#include <cmath>
#include <limits>

// VK-1935: wind, fog, clouds and the VFX noise scroll by a phase that is integrated from the shader clock and wrapped at
// the period of the shader term it feeds. The shaders' use of it is pinned in test_shader_clock.

namespace
{
    // The two sway terms of wind_common.glsl and mesh_grass.glsl.
    double swayShape(double phase)
    {
        return std::sin(phase) + 0.3 * std::sin(phase * 1.3 + 0.7);
    }
}

TEST_SUITE("ShaderPhase")
{
    TEST_CASE("the clock step is 0 on the first call, on a repeated time and when the clock is set back")
    {
        render::ShaderClockStep clock;
        CHECK(clock.advance(100.0) == 0.0);
        CHECK(clock.advance(100.5) == 0.5);
        CHECK(clock.advance(100.5) == 0.0); // the second call of a frame, or a paused game
        CHECK(clock.advance(20.0) == 0.0);  // Stop restored the clock
        CHECK(clock.advance(20.25) == 0.25);
    }

    TEST_CASE("a phase stays in its period and ignores a step that is not finite")
    {
        CHECK(render::advancePhase(4.5, 1.0, 5.0) == doctest::Approx(0.5));
        CHECK(render::advancePhase(0.5, -1.0, 5.0) == doctest::Approx(4.5));
        CHECK(render::advancePhase(1.0, 23.0, 5.0) == doctest::Approx(4.0));
        CHECK(render::advancePhase(1.0, std::numeric_limits<double>::infinity(), 5.0) == 1.0);
        CHECK(render::advancePhase(1.0, std::numeric_limits<double>::quiet_NaN(), 5.0) == 1.0);
    }

    TEST_CASE("a storm that builds up late in the game does not make the wind race")
    {
        const double frame = 1.0 / 60.0;
        const double lateClock = 600.0;
        const double rampSeconds = 30.0;
        const double calm = 1.6;
        const double storm = 30.6;

        render::ShaderClockStep clock;
        render::WindPhases phases;
        clock.advance(lateClock);
        const int frames = static_cast<int>(rampSeconds / frame);
        for (int i = 1; i <= frames; ++i)
        {
            const double speed = calm + (storm - calm) * i / frames;
            const double before = phases.sway;
            phases.advance(clock.advance(lateClock + i * frame), speed, 0.5);
            const double moved = render::wrapPhase(phases.sway - before, render::windSwayPeriod);
            // clock * speed would move by 600 * 29 / 1800 = 9.7 rad more in every frame.
            REQUIRE(moved == doctest::Approx(frame * speed));
        }
    }

    TEST_CASE("the phases do not depend on the frame rate")
    {
        const auto after = [](double seconds, int frames)
        {
            render::ShaderClockStep clock;
            render::WindPhases phases;
            clock.advance(0.0);
            for (int i = 1; i <= frames; ++i)
                phases.advance(clock.advance(seconds * i / frames), 3.7, 0.35);
            return phases;
        };
        const render::WindPhases slow = after(10.0, 625);
        const render::WindPhases fast = after(10.0, 1250);
        CHECK(slow.sway == doctest::Approx(37.0)); // 10 s * 3.7 rad/s
        CHECK(fast.sway == doctest::Approx(slow.sway));
        CHECK(slow.gust == doctest::Approx(0.5)); // 3.5 turns
        CHECK(fast.gust == doctest::Approx(slow.gust));
        CHECK(slow.turbulence == doctest::Approx(11.1)); // 37 * 0.3
        CHECK(fast.turbulence == doctest::Approx(slow.turbulence));
    }

    TEST_CASE("each period is a period of the shader term")
    {
        for (const double phase : {0.0, 1.0, 17.3, 60.0})
        {
            CAPTURE(phase);
            CHECK(std::abs(swayShape(phase + render::windSwayPeriod) - swayShape(phase)) < 1e-9);
        }

        // volumetric_inject.glsl moves the repeating fog texture by these parts of the offset.
        for (const double part : {0.6, 0.2, 0.4})
        {
            const double repeats = part * render::fogNoisePeriod;
            CHECK(repeats == doctest::Approx(std::round(repeats)));
        }
    }

    TEST_CASE("the simplex noise repeats after its scroll period, in every octave")
    {
        // vfx_particle_sim.glsl adds the offset to all three axes and scales the sum by the octave's frequency.
        for (const glm::dvec3 point : {glm::dvec3(0.31, 0.72, 0.18), glm::dvec3(-12.4, 3.9, 57.1)})
        {
            for (const double octave : {1.0, 2.0, 4.0, 8.0})
            {
                CAPTURE(octave);
                const double base = glm::simplex(point * octave);
                const double wrapped = glm::simplex((point + glm::dvec3(render::simplexScrollPeriod)) * octave);
                CHECK(std::abs(wrapped - base) < 1e-9);
            }
        }
        // Half of it is none, so the check can fail.
        const glm::dvec3 point(0.31, 0.72, 0.18);
        CHECK(std::abs(glm::simplex(point + glm::dvec3(render::simplexScrollPeriod * 0.5)) - glm::simplex(point)) > 1e-3);
    }
}
