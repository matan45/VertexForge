#include <doctest.h>

#include <postprocess/PostProcessTypes.hpp>
#include <postprocess/WeatherPostProcessState.hpp>

#include <cmath>
#include <string>

// VK-1804: the post-process values the Weather service drives. Weather sends only these every frame
// (ApplyWeatherPostProcessCommand) and the renderer patches its live settings with them, so
// applyWeatherState has to write exactly these seven values, leave every other setting alone (a full
// apply re-runs the upscaler, frame generation and Reflex) and report a change exactly when one of
// them differs.

using postprocess::PostProcessSettings;
using postprocess::WeatherPostProcessState;
using postprocess::applyWeatherState;
using postprocess::weatherStateOf;

namespace
{
    // Non-default values in every field of the two structs weather writes into (the volumetric fog
    // and the rain droplets) and in a sample of the others, so a write that strays outside the
    // weather values shows.
    PostProcessSettings sentinelSettings()
    {
        PostProcessSettings settings;
        settings.enabled = true;
        settings.toneMapping.enabled = true;
        settings.toneMapping.exposure = 1.7f;
        settings.upscale.enabled = true;
        settings.upscale.mode = postprocess::UpscaleMode::Auto;
        settings.upscale.quality = postprocess::UpscaleQuality::Performance;
        settings.upscale.rayReconstruction = true;
        settings.frameGen.enabled = true;
        settings.frameGen.numFramesToGenerate = 3;
        settings.reflex.enabled = true;
        settings.reflex.mode = postprocess::ReflexMode::OnBoost;
        settings.bloom.enabled = true;
        settings.bloom.intensity = 0.9f;
        settings.autoExposure.enabled = true;
        settings.colorGrading.primaryLutPath = "luts/sentinel.cube";
        settings.underwater.enabled = true;
        settings.ssr.enabled = true;
        settings.fxaa.enabled = true;

        auto& fog = settings.volumetricFog;
        fog.enabled = true;
        fog.quality = postprocess::VolumetricQuality::High;
        fog.uniformDensity = 0.11f;
        fog.fogColor[0] = 0.21f;
        fog.fogColor[1] = 0.22f;
        fog.fogColor[2] = 0.23f;
        fog.heightFogDensity = 0.12f;
        fog.heightFogFalloff = 0.31f;
        fog.heightFogOffset = 4.0f;
        fog.scatteringCoefficient = 0.32f;
        fog.absorptionCoefficient = 0.33f;
        fog.anisotropy = 0.34f;
        fog.temporalBlendFactor = 0.35f;
        fog.intensity = 1.36f;
        fog.ambientIntensity = 0.37f;
        fog.maxDistance = 380.0f;
        fog.giInjectionIntensity = 0.39f;
        fog.earlyTerminationThreshold = 0.04f;
        fog.noiseEnabled = true;
        fog.noiseScale = 0.041f;
        fog.noiseIntensity = 0.42f;
        fog.noiseSpeed = 0.043f;
        fog.noiseOctaves = 5;

        settings.rainDroplets.enabled = true;
        settings.rainDroplets.intensity = 0.51f;
        settings.rainDroplets.dropletScale = 1.52f;
        settings.rainDroplets.trailSpeed = 2.53f;
        return settings;
    }

    // Everything weather does not own: all the other fields of the two structs it writes into, and
    // sentinels in the settings a full apply pushes to the upscaler, frame generation and Reflex.
    void checkUnownedFieldsEqual(const PostProcessSettings& actual, const PostProcessSettings& expected)
    {
        CHECK(actual.enabled == expected.enabled);
        CHECK(actual.toneMapping.enabled == expected.toneMapping.enabled);
        CHECK(actual.toneMapping.exposure == expected.toneMapping.exposure);
        CHECK(actual.upscale.enabled == expected.upscale.enabled);
        CHECK(actual.upscale.mode == expected.upscale.mode);
        CHECK(actual.upscale.quality == expected.upscale.quality);
        CHECK(actual.upscale.rayReconstruction == expected.upscale.rayReconstruction);
        CHECK(actual.frameGen.enabled == expected.frameGen.enabled);
        CHECK(actual.frameGen.numFramesToGenerate == expected.frameGen.numFramesToGenerate);
        CHECK(actual.reflex.enabled == expected.reflex.enabled);
        CHECK(actual.reflex.mode == expected.reflex.mode);
        CHECK(actual.bloom.enabled == expected.bloom.enabled);
        CHECK(actual.bloom.intensity == expected.bloom.intensity);
        CHECK(actual.autoExposure.enabled == expected.autoExposure.enabled);
        CHECK(actual.colorGrading.primaryLutPath == expected.colorGrading.primaryLutPath);
        CHECK(actual.underwater.enabled == expected.underwater.enabled);
        CHECK(actual.ssr.enabled == expected.ssr.enabled);
        CHECK(actual.fxaa.enabled == expected.fxaa.enabled);

        const auto& fog = actual.volumetricFog;
        const auto& expectedFog = expected.volumetricFog;
        CHECK(fog.enabled == expectedFog.enabled);
        CHECK(fog.quality == expectedFog.quality);
        CHECK(fog.heightFogFalloff == expectedFog.heightFogFalloff);
        CHECK(fog.heightFogOffset == expectedFog.heightFogOffset);
        CHECK(fog.scatteringCoefficient == expectedFog.scatteringCoefficient);
        CHECK(fog.absorptionCoefficient == expectedFog.absorptionCoefficient);
        CHECK(fog.anisotropy == expectedFog.anisotropy);
        CHECK(fog.temporalBlendFactor == expectedFog.temporalBlendFactor);
        CHECK(fog.intensity == expectedFog.intensity);
        CHECK(fog.ambientIntensity == expectedFog.ambientIntensity);
        CHECK(fog.maxDistance == expectedFog.maxDistance);
        CHECK(fog.giInjectionIntensity == expectedFog.giInjectionIntensity);
        CHECK(fog.earlyTerminationThreshold == expectedFog.earlyTerminationThreshold);
        CHECK(fog.noiseEnabled == expectedFog.noiseEnabled);
        CHECK(fog.noiseScale == expectedFog.noiseScale);
        CHECK(fog.noiseIntensity == expectedFog.noiseIntensity);
        CHECK(fog.noiseSpeed == expectedFog.noiseSpeed);
        CHECK(fog.noiseOctaves == expectedFog.noiseOctaves);

        CHECK(actual.rainDroplets.dropletScale == expected.rainDroplets.dropletScale);
        CHECK(actual.rainDroplets.trailSpeed == expected.rainDroplets.trailSpeed);
    }

    // A state in which every value differs from sentinelSettings().
    WeatherPostProcessState otherState()
    {
        WeatherPostProcessState state;
        state.fogUniformDensity = 0.61f;
        state.fogHeightDensity = 0.62f;
        state.fogColor = {0.71f, 0.72f, 0.73f};
        state.rainDropletsEnabled = false;
        state.rainDropletsIntensity = 0.81f;
        return state;
    }
}

TEST_SUITE("WeatherPostProcessState")
{
    TEST_CASE("a default state holds the defaults of the settings it mirrors")
    {
        const WeatherPostProcessState defaults{};
        const PostProcessSettings settings{};

        CHECK(defaults.fogUniformDensity == settings.volumetricFog.uniformDensity);
        CHECK(defaults.fogHeightDensity == settings.volumetricFog.heightFogDensity);
        CHECK(defaults.fogColor[0] == settings.volumetricFog.fogColor[0]);
        CHECK(defaults.fogColor[1] == settings.volumetricFog.fogColor[1]);
        CHECK(defaults.fogColor[2] == settings.volumetricFog.fogColor[2]);
        CHECK(defaults.rainDropletsEnabled == settings.rainDroplets.enabled);
        CHECK(defaults.rainDropletsIntensity == settings.rainDroplets.intensity);
        CHECK((defaults == weatherStateOf(settings)));
    }

    TEST_CASE("weatherStateOf reads the seven weather values")
    {
        const PostProcessSettings settings = sentinelSettings();
        const WeatherPostProcessState state = weatherStateOf(settings);

        CHECK(state.fogUniformDensity == 0.11f);
        CHECK(state.fogHeightDensity == 0.12f);
        CHECK(state.fogColor[0] == 0.21f);
        CHECK(state.fogColor[1] == 0.22f);
        CHECK(state.fogColor[2] == 0.23f);
        CHECK(state.rainDropletsEnabled);
        CHECK(state.rainDropletsIntensity == 0.51f);
    }

    TEST_CASE("applyWeatherState writes the weather values and nothing else")
    {
        const PostProcessSettings before = sentinelSettings();
        PostProcessSettings settings = before;
        const WeatherPostProcessState state = otherState();

        CHECK(applyWeatherState(settings, state));

        CHECK(settings.volumetricFog.uniformDensity == 0.61f);
        CHECK(settings.volumetricFog.heightFogDensity == 0.62f);
        CHECK(settings.volumetricFog.fogColor[0] == 0.71f);
        CHECK(settings.volumetricFog.fogColor[1] == 0.72f);
        CHECK(settings.volumetricFog.fogColor[2] == 0.73f);
        CHECK_FALSE(settings.rainDroplets.enabled);
        CHECK(settings.rainDroplets.intensity == 0.81f);

        // Round trip: the settings now hold exactly the state.
        CHECK((weatherStateOf(settings) == state));

        checkUnownedFieldsEqual(settings, before);
    }

    TEST_CASE("applyWeatherState reports no change when the settings already hold the state")
    {
        const PostProcessSettings before = sentinelSettings();
        PostProcessSettings settings = before;

        CHECK_FALSE(applyWeatherState(settings, weatherStateOf(settings)));
        CHECK((weatherStateOf(settings) == weatherStateOf(before)));
        checkUnownedFieldsEqual(settings, before);

        // The second apply of a state is the no-op the renderer relies on to skip its work.
        const WeatherPostProcessState state = otherState();
        CHECK(applyWeatherState(settings, state));
        CHECK_FALSE(applyWeatherState(settings, state));
        CHECK_FALSE(applyWeatherState(settings, state));
    }

    TEST_CASE("each single weather value counts as a change")
    {
        const PostProcessSettings before = sentinelSettings();
        PostProcessSettings settings = before;
        WeatherPostProcessState state = weatherStateOf(settings);

        SUBCASE("fog uniform density") { state.fogUniformDensity = 0.9f; }
        SUBCASE("fog height density") { state.fogHeightDensity = 0.9f; }
        SUBCASE("fog colour red") { state.fogColor[0] = 0.9f; }
        SUBCASE("fog colour green") { state.fogColor[1] = 0.9f; }
        SUBCASE("fog colour blue") { state.fogColor[2] = 0.9f; }
        SUBCASE("rain droplets enabled") { state.rainDropletsEnabled = false; }
        SUBCASE("rain droplets intensity") { state.rainDropletsIntensity = 0.9f; }
        // The comparison is exact: the smallest possible step of a slow transition still counts.
        SUBCASE("one float step") { state.fogUniformDensity = std::nextafter(state.fogUniformDensity, 1.0f); }

        CHECK(applyWeatherState(settings, state));
        CHECK((weatherStateOf(settings) == state));
        CHECK_FALSE(applyWeatherState(settings, state));
        checkUnownedFieldsEqual(settings, before);
    }
}
