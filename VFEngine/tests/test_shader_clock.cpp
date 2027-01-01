#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <string>

// VK-1904: the camera time of both hosts and the billboard natives read ONE clock, Timer::getShaderTime(). An anchor
// set by Billboard::restart is compared in the shader with camera.time, so a second clock starts a play-once flipbook
// late or in the middle as soon as the game was paused or scaled. Wind, fog noise, render textures and the classic mesh
// path had clocks of their own (a fixed step per rendered frame, or 0). Tests has no GPU and does not link Core, Editor
// or Runtime, so these are source guards; the clock itself is tested in test_timer_gametime.

namespace
{
    namespace fs = std::filesystem;

    // Without comments and without any whitespace, so the checks survive reformatting.
    std::string compactEngineSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::size_t occurrences(const std::string& code, const std::string& needle)
    {
        std::size_t count = 0;
        for (std::size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("ShaderClock")
{
    TEST_CASE("VK-1904: both hosts feed the camera from the shader clock")
    {
        for (const std::string host : {"editor/windows/viewport/ViewPort.cpp", "runtime/handlers/RuntimeHandler.cpp"})
        {
            CAPTURE(host);
            const std::string code = compactEngineSource(host);
            CHECK(occurrences(code, "meshCameraCmd.time=") == 1);
            CHECK(occurrences(code, "meshCameraCmd.time=static_cast<float>(engineTime::Timer::getShaderTime());") == 1);
        }
    }

    TEST_CASE("VK-1904: the billboard natives restart and finish on the camera's clock")
    {
        const std::string code = compactEngineSource("core/adapters/api/BillboardAPI.cpp");
        // The same cast to float as the camera's, so a restart and that frame's camera time are equal.
        CHECK(occurrences(code, "comp->animStartTime=static_cast<float>(engineTime::Timer::getShaderTime());") == 1);
        CHECK(occurrences(code, "static_cast<float>(engineTime::Timer::getShaderTime())-*comp->animStartTime;") == 1);
        CHECK(occurrences(code, "engineTime::Timer::") == 2);
    }

    TEST_CASE("VK-1904: Time::setScale refuses a value that is not a finite number")
    {
        // extractFloat narrows to float, so a script's 1e39 arrives as infinity. There is no upper limit otherwise.
        const std::string code = compactEngineSource("core/adapters/api/TimeAPI.cpp");
        const std::size_t check = code.find("if(!std::isfinite(s))");
        const std::size_t use = code.find("engineTime::Timer::setTimeScale(");
        REQUIRE(check != std::string::npos);
        REQUIRE(use != std::string::npos);
        CHECK(check < use);
        CHECK(occurrences(code.substr(check, use - check), "returnvalue::Value(std::monostate{});") == 1);
        CHECK(occurrences(code, "engineTime::Timer::setTimeScale(") == 1);
    }

    TEST_CASE("VK-1904: the CPU decides how much foam history the merge pass keeps")
    {
        const std::string fft = compactEngineSource("graphics/render/water/OceanFFT.cpp");
        CHECK(occurrences(fft, "::water::foamPersistenceFor(config.foamPersistence,deltaTime,seaChanged);seaChanged=false;") == 1);
        CHECK(occurrences(fft, "seaChanged=seaChanged||spectrumChanged||newConfig.choppiness!=config.choppiness||"
                               "newConfig.foamThreshold!=config.foamThreshold;") == 1);
        // ocean_spectrum.glsl reads the gravity, so an edit of it rebuilds the spectrum.
        CHECK(occurrences(fft, "newConfig.amplitude!=config.amplitude||newConfig.gravity!=config.gravity;") == 1);
        CHECK(occurrences(fft, "*resources,deltaTime,foamPersistence,foamHistoryIndex);") == 1);
        const std::string pipelines = compactEngineSource("graphics/render/water/OceanFFTPipelines.cpp");
        CHECK(occurrences(pipelines, "pc.foamPersistence=foamPersistence;") == 1);

        // The shader applies it as it comes: the CPU twin of this line is water::combineFoam.
        const std::string merge = compactEngineSource("../resources/shaders/water/ocean_merge.glsl");
        CHECK(occurrences(merge, "max(instantFoam,mix(instantFoam,previousFoam,pc.foamPersistence));") == 1);
    }

    TEST_CASE("VK-1904: wind and fog noise follow the camera's clock, not the frame count")
    {
        // The main thread hands the clock over once per frame, in double.
        const std::string prepare = compactEngineSource("graphics/controllers/offscreen/FramePreparationSystemData.cpp");
        CHECK(occurrences(prepare, "renderHandler->setShaderTime(ctx.shaderTime);") == 1);
        const std::string controller = compactEngineSource("graphics/controllers/OffScreenControllerFrame.cpp");
        CHECK(occurrences(controller, "ctx.shaderTime=engineTime::Timer::getShaderTime();") == 1);
        const std::string handler = compactEngineSource("graphics/render/RenderPassHandlerDelegates.cpp");
        CHECK(occurrences(handler, "gpuDrivenRenderer->setShaderTime(time);") == 1);

        const std::string vegetation = compactEngineSource("graphics/render/gpudriven/GPUDrivenRendererVegetation.cpp");
        CHECK(occurrences(vegetation, "vegetation.windSystem->update(shaderTime,config);") == 1);
        const std::string compute = compactEngineSource("graphics/render/gpudriven/GPUDrivenRendererCompute.cpp");
        CHECK(occurrences(compute, "volumetricPipeline->update(") == 1);
        CHECK(occurrences(compute, "sunShadowsValid,shaderTime);") == 1);
    }

    TEST_CASE("VK-1935: nothing sends the clock times a speed that can change")
    {
        const std::string wind = compactEngineSource("graphics/render/vegetation/WindSystem.cpp");
        CHECK(occurrences(wind, "phases.advance(clock.advance(shaderTime),config.speed,config.gustFrequency);") == 1);
        CHECK(occurrences(wind, "shaderTime") == 2); // the parameter and the step
        const std::string fog = compactEngineSource("graphics/render/volumetric/VolumetricPipeline.cpp");
        CHECK(occurrences(fog, "advancePhase(noiseOffset,noiseClock.advance(shaderTime)*settings.noiseSpeed,") == 1);
        CHECK(occurrences(fog, "shaderTime") == 2);
        const std::string cloud = compactEngineSource("graphics/render/cloud/CloudPipeline.cpp");
        CHECK(occurrences(cloud, "(windClock.advance(shaderTime)*settings.windSpeed);") == 1);
        CHECK(occurrences(cloud, "shaderTime") == 2);
        CHECK(occurrences(cloud, "windOffset-=step;") == 1); // the noise is sampled at position + offset
        CHECK(occurrences(cloud, "params.windParams=glm::vec4(glm::vec3(windOffset),0.0f);") == 1);

        // The noise of the VFX forces moves with the tick deltas, not with the number of ticks.
        const std::string vfx = compactEngineSource("graphics/controllers/VFXSceneRenderer.cpp");
        CHECK(occurrences(vfx, "noiseTime+=deltaTime;") == 1);
        const std::string vfxGpu = compactEngineSource("graphics/controllers/VFXSceneRendererGPU.cpp");
        CHECK(occurrences(vfxGpu, "noiseOffset(f.scrollSpeed)") == 2);
        CHECK(occurrences(vfxGpu, "noiseOffset(1.0)") == 1);

        const auto shader = [](const std::string& name) { return compactEngineSource("../resources/shaders/" + name); };
        const std::string particles = shader("vfx/vfx_particle_sim.glsl");
        CHECK(occurrences(particles, "0.016") == 0);
        CHECK(occurrences(particles, "config.windNoise.y+vec3(config.windNoise.z);") == 1);
        CHECK(occurrences(particles, "noisePos+=vec3(config.turbulence.z);") == 1);
        CHECK(occurrences(particles, "config.curlNoiseParams.y+vec3(config.curlNoiseParams.z);") == 1);
        CHECK(occurrences(shader("cloud/cloud_raymarch.glsl"), "windParams.w") == 0);
        CHECK(occurrences(shader("volumetric/volumetric_inject.glsl"),
                          "vec3(noiseParams.z*0.6,noiseParams.z*0.2,noiseParams.z*0.4)") == 1); // fogNoisePeriod
    }

    TEST_CASE("VK-1935: both wind shaders read the phases of GPUWindData")
    {
        const std::string header = compactEngineSource("graphics/render/vegetation/WindSystem.hpp");
        CHECK(occurrences(header, "structGPUWindData{glm::vec4directionAndSpeed;glm::vec4gustParams;glm::vec4windPhases;};") == 1);
        for (const std::string name : {"vegetation/mesh_grass.glsl", "gpudriven/mesh_shader_gpudriven.glsl"})
        {
            CAPTURE(name);
            const std::string code = compactEngineSource("../resources/shaders/" + name);
            CHECK(occurrences(code, "{vec4windDirectionAndSpeed;vec4windGustParams;vec4windPhases;};") == 1);
            CHECK(occurrences(code, "windGustParams.w") == 0);
            CHECK(occurrences(code, "#include\"wind_common.glsl\"") +
                  occurrences(code, "#include\"../vegetation/wind_common.glsl\"") == 1);
            CHECK(occurrences(code, "dot(worldPos.xz,windDir.xz)") == 0); // VK-1961
        }
        const std::string common = compactEngineSource("../resources/shaders/vegetation/wind_common.glsl");
        CHECK(occurrences(common, "constfloatWIND_NOISE_CELLS=256.0f;") == 1); // render::windTurbulencePeriod
        CHECK(occurrences(common, "gustParams.w") == 0);
        CHECK(occurrences(common, "windSway(position,vec2(windDir.x,windDir.z),phases.x);") == 1);
    }

    TEST_CASE("VK-1935: the phase offset of a plant does not depend on the wind")
    {
        // An offset times the wind speed moves for as long as the speed changes.
        const std::string foliage = compactEngineSource("../resources/shaders/gpudriven/mesh_shader_gpudriven.glsl");
        CHECK(occurrences(foliage, "floatwindSeed=windHash(windOrigin.xz)*6.28318530718;") == 1);
        CHECK(occurrences(foliage, "vec3phases=windPhases.xyz+windSeed*vec3(1.0,0.5,0.3);") == 1);
        CHECK(occurrences(foliage, "windSeed") == 2);
        const std::string grass = compactEngineSource("../resources/shaders/vegetation/mesh_grass.glsl");
        CHECK(occurrences(grass, "windSway(worldPos.xz,windDir.xz,windPhases.x+windPhase);") == 1);
        CHECK(occurrences(grass, "sin((windPhases.y+windPhase*0.5)*6.28318+") == 1);
        CHECK(occurrences(grass, "windPhase*") == 1);
    }

    TEST_CASE("Render textures and the classic mesh path are drawn at the main camera's time")
    {
        const std::string controller = compactEngineSource("graphics/controllers/RenderTextureController.cpp");
        CHECK(occurrences(controller, "mainPassHandler->getCurrentTime()") == 1);
        const std::string viewport = compactEngineSource("graphics/render/RenderTextureViewPort.cpp");
        CHECK(occurrences(viewport, "ubo.time=time;") == 1);
        CHECK(occurrences(viewport, ".cullingMask=cullingMask,.time=time}") == 1);
        const std::string scene = compactEngineSource("graphics/render/gpudriven/GPUDrivenRendererScene.cpp");
        CHECK(occurrences(scene, ".time=params.time,") == 1);

        // A reflection probe keeps the default 0: its bake must not depend on when it runs.
        const std::string probes = compactEngineSource("graphics/render/probe/ReflectionProbeManager.cpp");
        CHECK(occurrences(probes, "captureViewport->render(") == 1);
        CHECK(occurrences(probes, "getCurrentTime()") == 0);

        const std::string handler = compactEngineSource("graphics/render/RenderPassHandlerDelegates.cpp");
        CHECK(occurrences(handler, "currentTime=time;meshPipeline->setMaterialTime(time);") == 1);
    }
}
