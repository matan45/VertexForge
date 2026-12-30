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
        const std::string frame = compactEngineSource("graphics/render/RenderPassHandlerAsyncCompute.cpp");
        CHECK(occurrences(frame, "updateWind(") == 2);
        CHECK(occurrences(frame, "updateWind(currentTime,") == 2);

        const std::string wind = compactEngineSource("graphics/render/vegetation/WindSystem.cpp");
        CHECK(occurrences(wind, "config.turbulenceScale,std::fmod(time,10000.0f)") == 1);
        CHECK(occurrences(wind, "+=") == 0); // no clock of its own

        const std::string fog = compactEngineSource("graphics/render/volumetric/VolumetricPipeline.cpp");
        CHECK(occurrences(fog, "std::fmod(time,1000.0f)*settings.noiseSpeed,") == 1);
        CHECK(occurrences(fog, "/60.0f") == 0);
        const std::string compute = compactEngineSource("graphics/render/gpudriven/GPUDrivenRendererCompute.cpp");
        CHECK(occurrences(compute, "volumetricPipeline->update(") == 1);
        CHECK(occurrences(compute, "sunShadowsValid,cachedCamera.time);") == 1);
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
