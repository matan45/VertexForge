#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <postprocess/PostProcessTypes.hpp>
#include <render/upscaling/StreamlineRequestGate.hpp>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1808: slDLSSSetOptions (the DLSS output size) and slDLSSGSetOptions (the Frame Generation sizes) were
// sent only by the full post-process apply, so after a resize Streamline kept the old sizes. Every size
// change ends in OffScreenViewPort::recreate, which now calls UpscaleManager::refreshSizeDependentOptions;
// that sends only what differs from the request Streamline last accepted. UpscaleManager.cpp needs the
// Streamline SDK, which Tests does not build against, so the decision is pinned here and the call sites are
// pinned as source text.

using postprocess::FrameGenSettings;
using postprocess::UpscaleQuality;
using render::upscaling::DLSSGRequest;
using render::upscaling::DLSSRequest;
using render::upscaling::StreamlineRequestGate;
using render::upscaling::dlssGRequestFor;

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

    std::string compactUpscaleManagerSource()
    {
        return compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.cpp");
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

    DLSSRequest dlss(UpscaleQuality quality, uint32_t width, uint32_t height)
    {
        DLSSRequest request{};
        request.quality = quality;
        request.outputWidth = width;
        request.outputHeight = height;
        return request;
    }
}

TEST_SUITE("StreamlineRequestGate")
{
    TEST_CASE("the first request is sent, whatever it is")
    {
        const StreamlineRequestGate<DLSSRequest> gate{};
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080)));
        CHECK(gate.shouldSend(DLSSRequest{}));
    }

    TEST_CASE("after a resize the accepted DLSS output size is stale and is sent again")
    {
        StreamlineRequestGate<DLSSRequest> gate;
        CHECK(gate.record(dlss(UpscaleQuality::Quality, 1920, 1080), true));

        // The same size and quality are what Streamline holds: nothing to send.
        CHECK_FALSE(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080)));
        CHECK_FALSE(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080))); // asking does not change it

        // The VK-1808 case: the window was resized, the output size moved.
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 2560, 1440)));
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1081)));
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 1921, 1080)));
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Balanced, 1920, 1080)));

        CHECK(gate.record(dlss(UpscaleQuality::Quality, 2560, 1440), true));
        CHECK_FALSE(gate.shouldSend(dlss(UpscaleQuality::Quality, 2560, 1440)));
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080)));
    }

    TEST_CASE("a refused request is logged once and keeps being sent")
    {
        StreamlineRequestGate<DLSSRequest> gate;
        const DLSSRequest request = dlss(UpscaleQuality::Performance, 3840, 2160);

        CHECK(gate.record(request, false));
        CHECK(gate.shouldSend(request));
        CHECK_FALSE(gate.record(request, false));
        CHECK(gate.shouldSend(request));

        // A different refused request is logged again.
        CHECK(gate.record(dlss(UpscaleQuality::Performance, 1920, 1080), false));
    }

    TEST_CASE("a refusal forgets the accepted request")
    {
        StreamlineRequestGate<DLSSRequest> gate;
        gate.record(dlss(UpscaleQuality::Quality, 1920, 1080), true);
        REQUIRE_FALSE(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080)));

        CHECK(gate.record(dlss(UpscaleQuality::Quality, 2560, 1440), false));

        // What Streamline holds is unknown after a refusal, so even the old size is sent again.
        CHECK(gate.shouldSend(dlss(UpscaleQuality::Quality, 1920, 1080)));
    }

    TEST_CASE("a success after a refusal is logged and clears the refusal")
    {
        StreamlineRequestGate<DLSSRequest> gate;
        const DLSSRequest request = dlss(UpscaleQuality::Quality, 1920, 1080);
        gate.record(request, false);
        REQUIRE_FALSE(gate.record(request, false));

        CHECK(gate.record(request, true));
        CHECK_FALSE(gate.shouldSend(request));
        CHECK(gate.record(request, false)); // the refusal was forgotten: logged again
    }

    TEST_CASE("reset makes the same request send and log again")
    {
        StreamlineRequestGate<DLSSGRequest> gate;
        const DLSSGRequest request = dlssGRequestFor(FrameGenSettings{true, 1}, 3, 1920, 1080, 1280, 720);
        gate.record(request, true);
        REQUIRE_FALSE(gate.shouldSend(request));

        gate.reset();
        CHECK(gate.shouldSend(request));

        gate.record(request, false);
        REQUIRE_FALSE(gate.record(request, false));
        gate.reset();
        CHECK(gate.record(request, false));
    }

    TEST_CASE("dlssGRequestFor fills the sizes the way applyFrameGenSettings always did")
    {
        static_assert(dlssGRequestFor(FrameGenSettings{true, 0}, 3, 1, 1, 1, 1).numFramesToGenerate == 1);
        static_assert(dlssGRequestFor(FrameGenSettings{true, 5}, 3, 1, 1, 1, 1).numFramesToGenerate == 3);

        const DLSSGRequest request = dlssGRequestFor(FrameGenSettings{true, 2}, 3, 2560, 1440, 1706, 960);
        CHECK(request.enabled);
        CHECK(request.numFramesToGenerate == 2);
        CHECK(request.numBackBuffers == 3);
        CHECK(request.colorWidth == 2560);       // the swap chain (display) size
        CHECK(request.colorHeight == 1440);
        CHECK(request.mvecDepthWidth == 1706);   // the render size
        CHECK(request.mvecDepthHeight == 960);

        CHECK_FALSE(dlssGRequestFor(FrameGenSettings{false, 1}, 0, 0, 0, 0, 0).enabled);
    }

    TEST_CASE("a Frame Generation request goes stale on any size or back-buffer change")
    {
        const FrameGenSettings settings{true, 1};
        StreamlineRequestGate<DLSSGRequest> gate;
        gate.record(dlssGRequestFor(settings, 3, 1920, 1080, 1280, 720), true);

        CHECK_FALSE(gate.shouldSend(dlssGRequestFor(settings, 3, 1920, 1080, 1280, 720)));
        CHECK(gate.shouldSend(dlssGRequestFor(settings, 3, 2560, 1440, 1706, 960))); // window resize
        CHECK(gate.shouldSend(dlssGRequestFor(settings, 3, 1920, 1080, 1152, 648))); // dynamic-resolution step
        CHECK(gate.shouldSend(dlssGRequestFor(settings, 2, 1920, 1080, 1280, 720))); // present mode changed
        CHECK(gate.shouldSend(dlssGRequestFor(FrameGenSettings{true, 2}, 3, 1920, 1080, 1280, 720)));
    }

    TEST_CASE("UpscaleManager builds DLSS and DLSS-G options in one place each")
    {
        const std::string code = compactUpscaleManagerSource();

        CHECK(countOccurrences(code, "sl::DLSSOptionsdlssOptions{};") == 1);
        CHECK(countOccurrences(code, "sl::DLSSGOptionsoptions{};") == 1);

        // Every send goes through the builder.
        CHECK(countOccurrences(code, "slDLSSSetOptions(") == 2);
        CHECK(countOccurrences(code, "slDLSSSetOptions(sl::ViewportHandle{0},makeDLSSOptions(") == 2);
        CHECK(countOccurrences(code, "slDLSSGSetOptions(") == 2);
        CHECK(countOccurrences(code, "slDLSSGSetOptions(sl::ViewportHandle{0},makeDLSSGOptions(") == 2);
    }

    TEST_CASE("the full post-process apply always sends and records the outcome")
    {
        const std::string code = compactUpscaleManagerSource();

        const std::string applySettings =
            bodyOf(code, "voidUpscaleManager::applySettings(", "UpscaleManager::");
        CHECK(applySettings.find("slDLSSSetOptions(") != std::string::npos);
        CHECK(applySettings.find("dlssRequestGate.record(request,ok)") != std::string::npos);
        CHECK(applySettings.find("shouldSend(") == std::string::npos);

        const std::string applyFrameGen =
            bodyOf(code, "voidUpscaleManager::applyFrameGenSettings(", "UpscaleManager::");
        CHECK(applyFrameGen.find("slDLSSGSetOptions(") != std::string::npos);
        CHECK(applyFrameGen.find("dlssGRequestGate.record(request,") != std::string::npos);
        CHECK(applyFrameGen.find("appliedFrameGenSettings=settings;") != std::string::npos);
        CHECK(applyFrameGen.find("dlssGRequestGate.reset();") != std::string::npos);
        CHECK(applyFrameGen.find("shouldSend(") == std::string::npos);
        // Its INFO log is unchanged by VK-1808.
        CHECK(applyFrameGen.find("vfLogInfo(\"DLSSFrameGeneration:") != std::string::npos);
    }

    TEST_CASE("refreshSizeDependentOptions sends only what changed and switches nothing on or off")
    {
        const std::string code = compactUpscaleManagerSource();
        const std::string refresh =
            bodyOf(code, "boolUpscaleManager::refreshSizeDependentOptions(uint32_tbackBufferCount)", "UpscaleManager::");

        // The sizes evaluate() tags with.
        CHECK(refresh.find("resolutionManager.getDisplayResolution()") != std::string::npos);
        CHECK(refresh.find("resolutionManager.getRenderResolution()") != std::string::npos);
        CHECK(refresh.find("dlssRequest.quality=activeQuality;") != std::string::npos);

        // DLSS: ask the gate, send, record.
        const size_t dlssAsk = refresh.find("if(dlssRequestGate.shouldSend(dlssRequest))");
        const size_t dlssSend = refresh.find("slDLSSSetOptions(");
        const size_t dlssRecord = refresh.find("dlssRequestGate.record(dlssRequest,ok)");
        REQUIRE(dlssAsk != std::string::npos);
        REQUIRE(dlssSend != std::string::npos);
        REQUIRE(dlssRecord != std::string::npos);
        CHECK(dlssAsk < dlssSend);
        CHECK(dlssSend < dlssRecord);

        // Frame Generation: only while it is active, with the settings of the last full apply.
        const size_t fgActive = refresh.find("if(frameGenActive)");
        const size_t fgRequest = refresh.find("dlssGRequestFor(appliedFrameGenSettings,backBufferCount,");
        const size_t fgAsk = refresh.find("if(dlssGRequestGate.shouldSend(dlssGRequest))");
        const size_t fgSend = refresh.find("slDLSSGSetOptions(");
        const size_t fgRecord = refresh.find("dlssGRequestGate.record(dlssGRequest,ok)");
        REQUIRE(fgActive != std::string::npos);
        REQUIRE(fgRequest != std::string::npos);
        REQUIRE(fgAsk != std::string::npos);
        REQUIRE(fgSend != std::string::npos);
        REQUIRE(fgRecord != std::string::npos);
        CHECK(fgActive < fgRequest);
        CHECK(fgRequest < fgAsk);
        CHECK(fgAsk < fgSend);
        CHECK(fgSend < fgRecord);

        // Switching features on or off, and re-arming Ray Reconstruction, stay with the full apply; a resize
        // logs at Debug level only (a window drag resizes many times).
        CHECK(refresh.find("frameGenActive=") == std::string::npos);
        CHECK(refresh.find("activeMode=") == std::string::npos);
        CHECK(refresh.find("dlssRRActive=") == std::string::npos);
        CHECK(refresh.find("dlssRREvalFailed=") == std::string::npos);
        CHECK(refresh.find("vfLogInfo(") == std::string::npos);
    }

    TEST_CASE("OffScreenViewPort::recreate hands Streamline the new sizes")
    {
        const std::string code =
            compactSource(fs::path("VFEngine") / "graphics" / "render" / "OffScreenViewPort.cpp");

        const std::string call = "if(upscaleManager&&upscaleManager->refreshSizeDependentOptions(swapChain.getImageCount()))"
                                 "renderPassHandler->resetUpscaleFirstFrame();";

        // Only recreate() calls it: every size change (resize, display settings, dynamic resolution, the full
        // post-process apply) ends there.
        CHECK(countOccurrences(code, "refreshSizeDependentOptions(") == 1);

        const std::string recreate =
            bodyOf(code, "voidOffScreenViewPort::recreate()", "OffScreenViewPort::getColorImage(");
        const size_t displaySet = recreate.find("resMgr.setDisplayResolution(displayExtent.width,displayExtent.height);");
        const size_t handlerRecreated = recreate.find("renderPassHandler->recreate();");
        const size_t refresh = recreate.find(call);
        REQUIRE(displaySet != std::string::npos);
        REQUIRE(handlerRecreated != std::string::npos);
        REQUIRE(refresh != std::string::npos);
        CHECK(displaySet < refresh);
        CHECK(handlerRecreated < refresh);
    }
}
