#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1830: UpscaleManager::reflexSleep, setMarkerMain and setMarkerRender returned while Reflex was off. Streamline
// (2.11.1, and 2.14.16 since VK-1831) wants the sleep every frame while Reflex is supported and the PCL markers every
// frame while PCL is supported, whatever the Reflex mode, and slReflexSetOptions called at least once (also with Off)
// before the first sleep. setVulkanDevice now sends Off once, before the render thread starts; the sleep runs once Streamline accepted
// options; the markers follow PCL support, which the VK-1827 guard turns off with Reflex. The render-thread marker no
// longer reads the main-thread-written reflexActive. UpscaleManager.cpp needs the Streamline SDK and MainLoop.cpp needs
// Core, which Tests does not build against, so both are pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // The text from `signature` to the next `next` (or to the end of the file).
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    std::string upscaleManagerSource()
    {
        return compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.cpp");
    }
}

TEST_SUITE("ReflexEveryFrame")
{
    TEST_CASE("the Reflex sleep follows Reflex support and the latency markers follow PCL support, not the Reflex mode")
    {
        const std::string code = upscaleManagerSource();

        // The old gates, which skipped the sleep and every marker while Reflex was off.
        CHECK(code.find("if(!reflexActive)return;") == std::string::npos);

        // Each gate is the first statement of its function.
        CHECK(countOccurrences(code, "voidUpscaleManager::reflexSleep(){#ifdefVF_STREAMLINE_ENABLED"
                                     "if(!reflexSupported||!reflexOptionsAccepted)return;") == 1);
        CHECK(countOccurrences(code, "voidUpscaleManager::setMarkerMain(FrameMarkermarker){#ifdefVF_STREAMLINE_ENABLED"
                                     "if(!pclSupported)return;") == 1);
        CHECK(countOccurrences(code, "voidUpscaleManager::setMarkerRender(FrameMarkermarker){#ifdefVF_STREAMLINE_ENABLED"
                                     "if(!pclSupported)return;") == 1);

        // The render-thread marker reads nothing the main thread writes after the device is set.
        const std::string render = bodyOf(code, "voidUpscaleManager::setMarkerRender(FrameMarkermarker)",
                                          "UpscaleManager::ReflexLatencyUpscaleManager::getLatency()");
        CHECK(render.find("reflexActive") == std::string::npos);
        CHECK(render.find("reflexOptionsAccepted") == std::string::npos);
        CHECK(render.find("slPCLSetMarker(toPCLMarker(marker),*token);") != std::string::npos);
    }

    TEST_CASE("setVulkanDevice sends Reflex Off once, right after the feature queries")
    {
        const std::string code = upscaleManagerSource();
        const std::string setDevice =
            bodyOf(code, "boolUpscaleManager::setVulkanDevice(core::Device&device)", "voidUpscaleManager::shutdown()");

        // VK-1827's flag is copied first, so the guard inside queryFeatureSupport sees it; Off follows the queries.
        CHECK(setDevice.find("validationWrapsHandles=device.validationWrapsHandles();queryFeatureSupport();"
                             "applyReflexSettings({});") != std::string::npos);
        // setVulkanDevice and shutdown are the only callers inside UpscaleManager.
        CHECK(countOccurrences(code, "applyReflexSettings({});") == 2);
    }

    TEST_CASE("queryFeatureSupport asks for PCL before the VK-1827 guard, which turns the markers off too")
    {
        const std::string code = upscaleManagerSource();
        const std::string query = bodyOf(code, "voidUpscaleManager::queryFeatureSupport()",
                                         "::postprocess::UpscaleModeUpscaleManager::resolveActiveMode(");

        const size_t reflexQueried = query.find("reflexSupported=(reflexResult==sl::Result::eOk);");
        const size_t pclQueried = query.find("sl::ResultpclResult=slIsFeatureSupported(sl::kFeaturePCL,adapterInfo);"
                                             "pclSupported=(pclResult==sl::Result::eOk);");
        const size_t guard = query.find("if(validationWrapsHandles&&(reflexSupported||dlssGSupported)){"
                                        "reflexSupported=false;dlssGSupported=false;pclSupported=false;");
        REQUIRE(reflexQueried != std::string::npos);
        REQUIRE(pclQueried != std::string::npos);
        REQUIRE(guard != std::string::npos);
        CHECK(reflexQueried < pclQueried);
        CHECK(pclQueried < guard);

        // Nothing else writes the flag the render thread reads.
        CHECK(countOccurrences(code, "pclSupported=") == 2);

        const std::string header =
            compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.hpp");
        CHECK(countOccurrences(header, "boolpclSupported=false;") == 1);
        CHECK(countOccurrences(header, "boolreflexOptionsAccepted=false;") == 1);
    }

    TEST_CASE("an accepted slReflexSetOptions arms the sleep, and shutdown switches an accepted Reflex off")
    {
        const std::string code = upscaleManagerSource();
        const std::string apply = bodyOf(code, "voidUpscaleManager::applyReflexSettings(",
                                         "void*UpscaleManager::acquireFrameToken(");

        const size_t sendAt = apply.find("slReflexSetOptions(");
        const size_t acceptedAt = apply.find(
            "if(result==sl::Result::eOk){reflexActive=settings.enabled;"
            "activeReflexMode=settings.enabled?settings.mode:::postprocess::ReflexMode::Off;"
            "reflexOptionsAccepted=true;}");
        const size_t recordAt = apply.find("if(reflexRequestGate.record(request,result==sl::Result::eOk))");
        REQUIRE(sendAt != std::string::npos);
        REQUIRE(acceptedAt != std::string::npos);
        REQUIRE(recordAt != std::string::npos);
        CHECK(sendAt < acceptedAt);
        CHECK(acceptedAt < recordAt);
        CHECK(countOccurrences(code, "reflexOptionsAccepted=true;") == 1);

        const std::string shutdownBody =
            bodyOf(code, "voidUpscaleManager::shutdown()", "voidUpscaleManager::queryFeatureSupport()");
        CHECK(shutdownBody.find("if(reflexOptionsAccepted)applyReflexSettings({});slShutdown();") != std::string::npos);
        CHECK(shutdownBody.find("deviceSet=false;reflexOptionsAccepted=false;") != std::string::npos);
        CHECK(shutdownBody.find("if(reflexActive)") == std::string::npos);
    }

    TEST_CASE("MainLoop's InputPing is the frame's first marker, before the sleep, the window poll and the render kick")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "core" / "core" / "MainLoop.cpp");
        const std::string run = bodyOf(code, "voidMainLoop::run()", "voidMainLoop::triggerResize()");

        const size_t tokenAt = run.find("reflex->beginReflexFrame();");
        const size_t pingAt = run.find("reflex->setMarkerMain(render::upscaling::UpscaleManager::FrameMarker::InputPing);");
        const size_t sleepAt = run.find("reflex->reflexSleep();");
        const size_t pollAt = run.find("mainWindow->pollEvents();");
        const size_t publishAt = run.find("reflex->publishRenderFrameIndex();");
        const size_t kickAt = run.find("frameCallback();");
        REQUIRE(tokenAt != std::string::npos);
        REQUIRE(pingAt != std::string::npos);
        REQUIRE(sleepAt != std::string::npos);
        REQUIRE(pollAt != std::string::npos);
        REQUIRE(publishAt != std::string::npos);
        REQUIRE(kickAt != std::string::npos);

        // Streamline's slPCLSetMarker caches its function pointer lazily without a lock: the first call must come from
        // the main thread before the render thread (kicked by frameCallback) sends its own markers.
        CHECK(run.find("reflex->setMarkerMain(") == pingAt);
        CHECK(tokenAt < pingAt);
        CHECK(pingAt < sleepAt);
        CHECK(sleepAt < pollAt);
        CHECK(pingAt < publishAt);
        CHECK(publishAt < kickAt);
    }
}
