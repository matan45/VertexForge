#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1830: UpscaleManager::reflexSleep, setMarkerMain and setMarkerRender returned while Reflex was off. Streamline
// (2.11.1, and 2.14.16 since VK-1831) wants the sleep every frame while Reflex is supported and the PCL markers every
// frame while PCL is supported, whatever the Reflex mode, and slReflexSetOptions called at least once (also with Off)
// before the first sleep. setVulkanDevice now sends Off once, before the render thread starts; the sleep runs once
// Streamline accepted options; the markers follow PCL support, which the VK-1827 guard turns off with Reflex. The render-thread marker no
// longer reads the main-thread-written reflexActive. UpscaleManager.cpp needs the Streamline SDK and MainLoop.cpp needs
// Core, which Tests does not build against, so both are pinned as source text.
// VK-1840: MainLoop also sent InputPing (PCLMarker::ePCLatencyPing) every frame. The ping answers Streamline's PCL stats
// message, which sl.pcl posts only while an ETW consumer enables PCL, so a per-frame ping skewed that stream:
// queryFeatureSupport now reads the message id once (slPCLGetState, after the VK-1827 guard), and MainLoop sends
// InputPing only when window::PclPingWatcher saw the message removed from the main thread's queue during this frame's
// poll (the watcher itself is tested by test_pcl_ping_watcher).
// VK-1841: MainLoop sent SimulationEnd after frameCallback returned, but the frame graph's "Render" task inside the
// callback had already woken the render thread, whose RenderSubmitStart uses the same token. MainLoop's renderFn now
// sends it (UpscaleManager::markSimulationEnd, at most once per token) just before RenderController::render() wakes the
// render thread, and the loop calls it again after frameCallback for a frame that kicked no render. FrameMarker has no
// SimulationEnd, so setMarkerMain cannot send it.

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

    TEST_CASE("VK-1840: MainLoop sends InputPing only for Streamline's stats ping, after the poll, on this frame's token")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "core" / "core" / "MainLoop.cpp");
        const std::string run = bodyOf(code, "voidMainLoop::run()", "voidMainLoop::triggerResize()");

        const std::string guardedPing = "if(reflex&&pclPing&&pclPing->takePing())"
                                        "reflex->setMarkerMain(render::upscaling::UpscaleManager::FrameMarker::InputPing);";
        const size_t optionalAt = run.find("std::optional<window::PclPingWatcher>pclPing;");
        const size_t idCheckedAt = run.find("pclSource&&pclSource->getPclStatsWindowMessage()!=0");
        const size_t watcherAt = run.find("pclPing.emplace(pclSource->getPclStatsWindowMessage());");
        const size_t loopAt = run.find("while(!mainWindow->shouldClose())");
        const size_t tokenAt = run.find("reflex->beginReflexFrame();");
        const size_t sleepAt = run.find("reflex->reflexSleep();");
        const size_t pollAt = run.find("mainWindow->pollEvents();");
        const size_t pingAt = run.find(guardedPing);
        const size_t simulationAt =
            run.find("reflex->setMarkerMain(render::upscaling::UpscaleManager::FrameMarker::SimulationStart);");
        const size_t publishAt = run.find("reflex->publishRenderFrameIndex();");
        const size_t kickAt = run.find("frameCallback();");
        REQUIRE(optionalAt != std::string::npos);
        REQUIRE(idCheckedAt != std::string::npos);
        REQUIRE(watcherAt != std::string::npos);
        REQUIRE(loopAt != std::string::npos);
        REQUIRE(tokenAt != std::string::npos);
        REQUIRE(sleepAt != std::string::npos);
        REQUIRE(pollAt != std::string::npos);
        REQUIRE(pingAt != std::string::npos);
        REQUIRE(simulationAt != std::string::npos);
        REQUIRE(publishAt != std::string::npos);
        REQUIRE(kickAt != std::string::npos);

        // The watcher is created once, before the first frame, and only for a message id Streamline reported.
        CHECK(optionalAt < idCheckedAt);
        CHECK(idCheckedAt < watcherAt);
        CHECK(watcherAt < loopAt);
        CHECK(countOccurrences(code, "pclPing.emplace(") == 1);
        CHECK(code.find("#include\"../window/PclPingWatcher.hpp\"") != std::string::npos);

        // The token is minted and the sleep taken before the poll; the ping, when Streamline's message arrived during
        // that poll, goes on this frame's token, before SimulationStart. Streamline's slPCLSetMarker caches its
        // function pointer lazily without a lock: the first call (that ping or SimulationStart) must still come from
        // the main thread before the render thread (kicked by frameCallback) sends its own markers.
        CHECK(loopAt < tokenAt);
        CHECK(tokenAt < sleepAt);
        CHECK(sleepAt < pollAt);
        CHECK(pollAt < pingAt);
        CHECK(pingAt < simulationAt);
        CHECK(simulationAt < publishAt);
        CHECK(publishAt < kickAt);
        CHECK(run.find("reflex->setMarkerMain(") == pingAt + guardedPing.find("reflex->setMarkerMain("));

        // No unconditional ping is left: the guarded one is the only InputPing.
        CHECK(countOccurrences(code, guardedPing) == 1);
        CHECK(countOccurrences(code, "FrameMarker::InputPing") == 1);
    }

    TEST_CASE("VK-1840: queryFeatureSupport reads Streamline's PCL stats message once, after the VK-1827 guard")
    {
        const std::string code = upscaleManagerSource();
        const std::string query = bodyOf(code, "voidUpscaleManager::queryFeatureSupport()",
                                         "::postprocess::UpscaleModeUpscaleManager::resolveActiveMode(");

        const size_t guard = query.find("if(validationWrapsHandles&&(reflexSupported||dlssGSupported)){"
                                        "reflexSupported=false;dlssGSupported=false;pclSupported=false;");
        // Reset first, so a second query cannot keep a stale id; read only while PCL is supported; the field is used
        // only when the call succeeded (PCLState's constructor leaves it unset).
        const size_t stateRead = query.find("pclStatsWindowMessage=0;if(pclSupported){sl::PCLStatepclState{};"
                                            "constsl::ResultstateResult=slPCLGetState(pclState);"
                                            "if(stateResult==sl::Result::eOk)"
                                            "pclStatsWindowMessage=pclState.statsWindowMessage;");
        REQUIRE(guard != std::string::npos);
        REQUIRE(stateRead != std::string::npos);

        // After the guard's closing brace, so a PCL the guard turned off is never asked.
        const size_t guardEnd = query.find('}', guard);
        REQUIRE(guardEnd != std::string::npos);
        CHECK(guardEnd < stateRead);

        CHECK(countOccurrences(code, "slPCLGetState(") == 1);
        // The reset before the read, the read, and the shutdown reset.
        CHECK(countOccurrences(code, "pclStatsWindowMessage=") == 3);
        // sl.reflex copies ReflexOptions::idThread / virtualKey into the PCL options on every slReflexSetOptions, so
        // the engine never sets them itself.
        CHECK(countOccurrences(code, "slPCLSetOptions") == 0);

        const std::string shutdownBody =
            bodyOf(code, "voidUpscaleManager::shutdown()", "voidUpscaleManager::queryFeatureSupport()");
        CHECK(shutdownBody.find("reflexOptionsAccepted=false;pclStatsWindowMessage=0;instance=nullptr;") !=
              std::string::npos);

        const std::string header =
            compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.hpp");
        CHECK(countOccurrences(header, "uint32_tpclStatsWindowMessage=0;") == 1);
        CHECK(countOccurrences(header, "uint32_tgetPclStatsWindowMessage()const{returnpclStatsWindowMessage;}") == 1);
    }

    TEST_CASE("VK-1841: SimulationEnd goes out from the render handoff, before the render thread wakes, once per token")
    {
        const std::string loop = compactSource(fs::path("VFEngine") / "core" / "core" / "MainLoop.cpp");

        // The render handoff (the frame graph's "Render" task) ends the simulation, then wakes the render thread.
        const std::string init = bodyOf(loop, "voidMainLoop::init()", "voidMainLoop::run()");
        CHECK(countOccurrences(init, "renderFn=[this](){"
                                     "if(auto*reflex=render::upscaling::UpscaleManager::getMutableInstance())"
                                     "reflex->markSimulationEnd();renderController->render();};") == 1);

        // The fallback is the loop's last statement, right after the frame callback: it sends only for a frame that
        // kicked no render.
        const std::string run = bodyOf(loop, "voidMainLoop::run()", "voidMainLoop::triggerResize()");
        CHECK(run.ends_with("frameCallback();}if(reflex)reflex->markSimulationEnd();}}"));
        CHECK(countOccurrences(loop, "->markSimulationEnd();") == 2);
        CHECK(loop.find("FrameMarker::SimulationEnd") == std::string::npos);

        // Sent while PCL is supported, on the main-thread token, at most once per minted token.
        const std::string code = upscaleManagerSource();
        CHECK(countOccurrences(code, "voidUpscaleManager::markSimulationEnd(){#ifdefVF_STREAMLINE_ENABLED"
                                     "if(!pclSupported)return;") == 1);
        const std::string mark = bodyOf(code, "voidUpscaleManager::markSimulationEnd()",
                                        "voidUpscaleManager::setMarkerRender(FrameMarkermarker)");
        const size_t mintedAt = mark.find("constuint32_tminted=reflexFrameIndex.load(std::memory_order_acquire);");
        const size_t onceAt =
            mark.find("if(simulationEndSentFor.exchange(minted,std::memory_order_acq_rel)==minted)return;");
        const size_t tokenAt = mark.find("acquireFrameToken(minted-1)");
        const size_t sendAt = mark.find("slPCLSetMarker(sl::PCLMarker::eSimulationEnd,*token);");
        REQUIRE(mintedAt != std::string::npos);
        REQUIRE(onceAt != std::string::npos);
        REQUIRE(tokenAt != std::string::npos);
        REQUIRE(sendAt != std::string::npos);
        CHECK(mintedAt < onceAt);
        CHECK(onceAt < tokenAt);
        CHECK(tokenAt < sendAt);
        CHECK(mark.find("lastKickedFrameIndex") == std::string::npos);
        CHECK(countOccurrences(code, "PCLMarker::eSimulationEnd") == 1);
        CHECK(countOccurrences(code, "simulationEndSentFor") == 1);

        const std::string header =
            compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.hpp");
        CHECK(countOccurrences(header, "enumclassFrameMarker{InputPing,SimulationStart,RenderSubmitStart,"
                                       "RenderSubmitEnd,PresentStart,PresentEnd};") == 1);
        CHECK(countOccurrences(header, "voidmarkSimulationEnd();") == 1);
        CHECK(countOccurrences(header, "std::atomic<uint32_t>simulationEndSentFor{0};") == 1);

        // The render thread sends only the submit and present markers.
        CHECK(compactSource(fs::path("VFEngine") / "graphics" / "core" / "RenderManager.cpp").find("SimulationEnd") ==
              std::string::npos);
    }
}
