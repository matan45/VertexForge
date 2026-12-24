// CPU-only coverage for the VK-1453 (Phase 4) per-effect scalability resolver in
// VFXScalability.hpp:
//
//   * A disabled profile resolves to the neutral level (spawnRateScale=1,
//     maxParticles=-1, cullDistance=-1, updateInterval=1, rendererEnabled=true)
//     regardless of what its levels contain — existing effects are unaffected.
//   * An enabled profile returns the level for the requested tier.
//   * An out-of-range tier index is clamped to the top tier.
//   * A throttled emitter (updateInterval > 1) simulates the time of the ticks it
//     skipped, in steps that stay short (simulatesOnTick).
//
// Pure function of VFXScalability — no render/GPU types, no Vulkan device.

#include <doctest.h>

#include <vfx/VFXScalability.hpp>

#include <algorithm>
#include <cstdint>

namespace
{
    // A profile with a distinct value in every field of every tier so a wrong
    // index or field is caught.
    vfx::VFXScalability makeDistinctProfile()
    {
        vfx::VFXScalability profile;
        profile.enabled = true;
        for (int i = 0; i < vfx::kVFXQualityTierCount; ++i)
        {
            vfx::VFXScalabilityLevel& level = profile.levels[i];
            level.spawnRateScale = 0.1f * static_cast<float>(i + 1);
            level.maxParticles = 10 * (i + 1);
            level.cullDistance = 100.0f * static_cast<float>(i + 1);
            level.updateInterval = i + 1;
            level.rendererEnabled = (i != 0);
        }
        return profile;
    }

    void checkLevelEqual(const vfx::VFXScalabilityLevel& a, const vfx::VFXScalabilityLevel& b)
    {
        CHECK(a.spawnRateScale == doctest::Approx(b.spawnRateScale));
        CHECK(a.maxParticles == b.maxParticles);
        CHECK(a.cullDistance == doctest::Approx(b.cullDistance));
        CHECK(a.updateInterval == b.updateInterval);
        CHECK(a.rendererEnabled == b.rendererEnabled);
    }
}

TEST_SUITE("VFXScalability")
{
    TEST_CASE("a disabled profile resolves to the neutral level regardless of levels")
    {
        vfx::VFXScalability profile = makeDistinctProfile();
        profile.enabled = false; // authored levels must be ignored

        const vfx::VFXScalabilityLevel neutral{}; // struct defaults
        for (int i = 0; i < vfx::kVFXQualityTierCount; ++i)
        {
            const auto resolved = vfx::resolveScalability(profile, static_cast<vfx::VFXQualityTier>(i));
            checkLevelEqual(resolved, neutral);
        }

        // Spell out the neutral defaults explicitly.
        const auto resolved = vfx::resolveScalability(profile, vfx::VFXQualityTier::Low);
        CHECK(resolved.spawnRateScale == doctest::Approx(1.0f));
        CHECK(resolved.maxParticles == -1);
        CHECK(resolved.cullDistance == doctest::Approx(-1.0f));
        CHECK(resolved.updateInterval == 1);
        CHECK(resolved.rendererEnabled == true);
    }

    TEST_CASE("an enabled profile returns the level for the requested tier")
    {
        const vfx::VFXScalability profile = makeDistinctProfile();

        checkLevelEqual(vfx::resolveScalability(profile, vfx::VFXQualityTier::Low), profile.levels[0]);
        checkLevelEqual(vfx::resolveScalability(profile, vfx::VFXQualityTier::Medium), profile.levels[1]);
        checkLevelEqual(vfx::resolveScalability(profile, vfx::VFXQualityTier::High), profile.levels[2]);
        checkLevelEqual(vfx::resolveScalability(profile, vfx::VFXQualityTier::Ultra), profile.levels[3]);
    }

    TEST_CASE("an out-of-range tier is clamped to the top tier")
    {
        const vfx::VFXScalability profile = makeDistinctProfile();

        // Values past Ultra (3) clamp to the last tier.
        checkLevelEqual(vfx::resolveScalability(profile, static_cast<vfx::VFXQualityTier>(7)),
                        profile.levels[vfx::kVFXQualityTierCount - 1]);
        checkLevelEqual(vfx::resolveScalability(profile, static_cast<vfx::VFXQualityTier>(255)),
                        profile.levels[vfx::kVFXQualityTierCount - 1]);
    }

    TEST_CASE("a throttled emitter simulates all the time, in fewer and bounded steps")
    {
        constexpr float TICK = 0.016f;
        constexpr uint32_t TICK_COUNT = 960;
        struct Throttle
        {
            int updateInterval;
            int steps;
            float longestStep;
        };
        // At this rate a 16-tick step would take 0.256 s. It is split into three.
        for (const Throttle& throttle : {Throttle{1, 960, TICK}, Throttle{2, 480, 2.0f * TICK},
                                         Throttle{4, 240, 4.0f * TICK}, Throttle{16, 180, 6.0f * TICK}})
        {
            CAPTURE(throttle.updateInterval);
            float waitingTime = 0.0f;
            float simulatedTime = 0.0f;
            float longestStep = 0.0f;
            int steps = 0;
            for (uint32_t tick = 0; tick < TICK_COUNT; ++tick)
            {
                waitingTime += TICK;
                if (vfx::simulatesOnTick(throttle.updateInterval, tick, waitingTime, TICK))
                {
                    simulatedTime += waitingTime;
                    longestStep = std::max(longestStep, waitingTime);
                    waitingTime = 0.0f;
                    ++steps;
                }
            }
            CHECK(simulatedTime + waitingTime == doctest::Approx(TICK * TICK_COUNT).epsilon(0.001));
            CHECK(steps == throttle.steps);
            CHECK(longestStep == doctest::Approx(throttle.longestStep));
            CHECK(longestStep <= vfx::kMaxThrottledStep);
        }
    }

    TEST_CASE("throttling never makes a slow frame's step longer than the frame")
    {
        CHECK(vfx::simulatesOnTick(4, 1, 0.06f, 0.06f));
        CHECK_FALSE(vfx::simulatesOnTick(4, 1, 0.016f, 0.016f));
        CHECK(vfx::simulatesOnTick(4, 8, 0.016f, 0.016f));
    }

    TEST_CASE("an emitter without a throttle simulates on every tick")
    {
        // An asset may hold any number: only the editor keeps it within 1..16.
        for (const int updateInterval : {1, 0, -3})
        {
            CAPTURE(updateInterval);
            CHECK(vfx::simulatesOnTick(updateInterval, 7, 0.001f, 0.001f));
        }
    }
}
