#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>
#include "tools/UpscalerReport.hpp"

#include "events/EventDispatcher.hpp"

#include <cctype>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// VK-1821: effective.upscaler of render_settings_get / render_settings_set and its warnings, from hand-filled live
// settings and status (no engine): what is requested, what Streamline accepted, why a feature is unsupported and
// (VK-1986) what Streamline refused a supported one with.
namespace
{
    namespace fs = std::filesystem;
    namespace env = mcp::tools::env;
    using ::postprocess::ReflexMode;
    using ::postprocess::UpscaleFeatureSupport;
    using ::postprocess::UpscaleMode;
    using ::postprocess::UpscaleQuality;
    using ::postprocess::UpscaleResults;
    using ::postprocess::UpscaleSupport;
    using ::postprocess::UpscaleUnsupportedReason;

    struct Case
    {
        ::postprocess::PostProcessSettings live;
        env::UpscalerState state;

        services::UpscaleStatus& status() { return *state.status; }
        UpscaleSupport& support() { return *state.support; }
        UpscaleResults& results() { return *state.results; }
        nlohmann::json json() const { return env::upscalerJson(live, state); }
        std::vector<std::string> warnings() const { return env::upscalerWarnings(live, state); }
    };

    // An RTX machine where nothing is requested and nothing runs.
    Case supportedMachine()
    {
        Case c;
        services::UpscaleStatus status;
        status.streamlineAvailable = true;
        status.dlssSupported = true;
        status.dlssGSupported = true;
        status.reflexSupported = true;
        status.dlssRRSupported = true;
        status.renderWidth = 2560;
        status.renderHeight = 1440;
        status.displayWidth = 2560;
        status.displayHeight = 1440;
        c.state.status = status;
        const UpscaleFeatureSupport supported{UpscaleUnsupportedReason::None, "Ok"};
        c.state.support = UpscaleSupport{supported, supported, supported, supported};
        c.state.results = UpscaleResults{};
        return c;
    }

    // DLSS Quality and Frame Generation run; the user left Reflex off, so Frame Generation forces it.
    Case frameGenRunning()
    {
        Case c = supportedMachine();
        c.live.upscale.enabled = true;
        c.live.upscale.mode = UpscaleMode::DLSS;
        c.live.upscale.quality = UpscaleQuality::Quality;
        c.live.frameGen.enabled = true;
        c.live.frameGen.numFramesToGenerate = 1;
        c.live.reflex.enabled = false;
        c.status().activeMode = UpscaleMode::DLSS;
        c.status().renderWidth = 1706;
        c.status().renderHeight = 960;
        c.status().frameGenActive = true;
        c.status().reflexActive = true;
        c.status().reflexMode = ReflexMode::On;
        c.status().latencyValid = true;
        c.status().gpuFrameTimeUs = 8123;
        c.status().totalLatencyUs = 9400;
        return c;
    }

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    void checkOnlyWarning(const Case& c, const std::string& start)
    {
        const std::vector<std::string> warnings = c.warnings();
        INFO("expected one warning starting with: " << start);
        REQUIRE(warnings.size() == 1);
        INFO("got: " << warnings[0]);
        CHECK(warnings[0].starts_with(start));
    }

    // A source file without comments and without any whitespace, so the check survives reformatting.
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
}

TEST_CASE("mcp upscaler report: everything runs - every key, exactly")
{
    const nlohmann::json expected{
        {"requested", true},
        {"quality", "Quality"},
        {"active", true},
        {"dlssSupported", true},
        {"dlssUnsupportedReason", nullptr},
        {"dlssRefusal", nullptr},
        {"overVideoMemoryBudget", false},
        {"rayReconstruction", {{"supported", true}, {"unsupportedReason", nullptr}, {"requested", false},
                               {"active", false}, {"fallback", false}, {"refusal", nullptr}}},
        {"renderResolution", nlohmann::json::array({1706, 960})},
        {"displayResolution", nlohmann::json::array({2560, 1440})},
        {"frameGen", {{"supported", true}, {"unsupportedReason", nullptr}, {"requested", true}, {"active", true},
                      {"refusal", nullptr}, {"numFramesToGenerate", 1}}},
        {"reflex", {{"supported", true}, {"unsupportedReason", nullptr}, {"requestedMode", "Off"}, {"active", true},
                    {"refusal", nullptr}, {"mode", "On"}, {"forcedByFrameGen", true}}},
        {"latency", {{"gpuFrameTimeUs", 8123}, {"totalLatencyUs", 9400}}}
    };
    const nlohmann::json actual = frameGenRunning().json();
    INFO("expected " << expected.dump());
    INFO("actual   " << actual.dump());
    CHECK(actual == expected);
}

TEST_CASE("mcp upscaler report: Reflex is forced only while Frame Generation runs and the user left it off")
{
    Case c = frameGenRunning();
    c.live.reflex.enabled = true;
    c.live.reflex.mode = ReflexMode::OnBoost;
    c.status().reflexMode = ReflexMode::OnBoost;
    nlohmann::json reflex = c.json()["reflex"];
    CHECK(reflex["forcedByFrameGen"] == false);
    CHECK(reflex["requestedMode"] == "OnBoost");
    CHECK(reflex["mode"] == "OnBoost");

    // An enabled Reflex whose mode is Off is asked for as On (effectiveReflexFor).
    c.live.reflex.mode = ReflexMode::Off;
    CHECK(c.json()["reflex"]["requestedMode"] == "On");

    const Case idle = supportedMachine();
    reflex = idle.json()["reflex"];
    CHECK(reflex["forcedByFrameGen"] == false);
    CHECK(reflex["active"] == false);
    CHECK(reflex["requestedMode"] == "Off");
    CHECK(reflex["mode"] == "Off");
}

TEST_CASE("mcp upscaler report: a latency Streamline did not measure is null, never 0")
{
    Case c = frameGenRunning();
    c.status().totalLatencyUs = 0;
    CHECK(c.json()["latency"] == nlohmann::json{{"gpuFrameTimeUs", 8123}, {"totalLatencyUs", nullptr}});

    c.status().totalLatencyUs = 9400;
    c.status().gpuFrameTimeUs = 0;
    CHECK(c.json()["latency"] == nlohmann::json{{"gpuFrameTimeUs", nullptr}, {"totalLatencyUs", 9400}});

    c.status().latencyValid = false;
    REQUIRE(c.json().contains("latency"));
    CHECK(c.json()["latency"].is_null());
}

TEST_CASE("mcp upscaler report: the resolutions come from the status, with or without Streamline")
{
    Case c = supportedMachine();
    c.status().streamlineAvailable = false;
    c.status().dlssSupported = false;
    CHECK(c.json()["renderResolution"] == nlohmann::json::array({2560, 1440}));
    CHECK(c.json()["displayResolution"] == nlohmann::json::array({2560, 1440}));

    c.status().renderWidth = 0;
    c.status().renderHeight = 0;
    c.status().displayWidth = 0;
    c.status().displayHeight = 0;
    const nlohmann::json unknown = c.json();
    REQUIRE(unknown.contains("renderResolution"));
    REQUIRE(unknown.contains("displayResolution"));
    CHECK(unknown["renderResolution"].is_null());
    CHECK(unknown["displayResolution"].is_null());
}

TEST_CASE("mcp upscaler report: an unsupported feature names its cause when it is known")
{
    Case c = supportedMachine();
    c.status().dlssGSupported = false;

    for (const UpscaleUnsupportedReason reason :
         {UpscaleUnsupportedReason::StreamlineUnavailable, UpscaleUnsupportedReason::ValidationWrapsHandles,
          UpscaleUnsupportedReason::HardwareSchedulingOff, UpscaleUnsupportedReason::DriverOutOfDate,
          UpscaleUnsupportedReason::OSOutOfDate, UpscaleUnsupportedReason::AdapterNotSupported,
          UpscaleUnsupportedReason::NotLoaded, UpscaleUnsupportedReason::Other})
    {
        CAPTURE(static_cast<int>(reason));
        c.support().frameGeneration = {reason, ""};
        const nlohmann::json frameGen = c.json()["frameGen"];
        CHECK(frameGen["supported"] == false);
        REQUIRE(frameGen["unsupportedReason"].is_string());
        CHECK_FALSE(frameGen["unsupportedReason"].get<std::string>().empty());
        CHECK_FALSE(contains(frameGen["unsupportedReason"].get<std::string>(), "()"));
    }

    // The VK-1827 guard: the GPU is fine, and Streamline said yes.
    c.support().frameGeneration = {UpscaleUnsupportedReason::ValidationWrapsHandles, "Ok"};
    const std::string wrapped = c.json()["frameGen"]["unsupportedReason"].get<std::string>();
    CHECK(contains(wrapped, "validation layer"));
    CHECK(contains(wrapped, "unique_handles"));
    CHECK_FALSE(contains(wrapped, "GPU does not support"));
    CHECK_FALSE(contains(wrapped, "Streamline: Ok"));

    c.support().frameGeneration = {UpscaleUnsupportedReason::HardwareSchedulingOff, "ErrorOSDisabledHWS"};
    const std::string scheduling = c.json()["frameGen"]["unsupportedReason"].get<std::string>();
    CHECK(contains(scheduling, "GPU scheduling"));
    CHECK(contains(scheduling, "ErrorOSDisabledHWS"));

    // Each feature reports its own cause; a supported one reports none.
    CHECK(c.json()["dlssUnsupportedReason"].is_null());
    CHECK(c.json()["reflex"]["unsupportedReason"].is_null());
    CHECK(c.json()["rayReconstruction"]["unsupportedReason"].is_null());

    // Without the support query the cause is unknown, unless Streamline itself is missing.
    c.state.support.reset();
    CHECK(c.json()["frameGen"]["unsupportedReason"].is_null());
    c.status().streamlineAvailable = false;
    CHECK(c.json()["frameGen"]["unsupportedReason"] == "NVIDIA Streamline did not start (see logs_read)");
}

TEST_CASE("mcp upscaler report: one warning per state that needs explaining")
{
    CHECK(supportedMachine().warnings().empty());
    checkOnlyWarning(frameGenRunning(), "Reflex runs although postProcess.reflex.enabled is false");

    SUBCASE("DLSS requested but unsupported")
    {
        Case c = supportedMachine();
        c.live.upscale.enabled = true;
        c.live.upscale.mode = UpscaleMode::DLSS;
        c.status().dlssSupported = false;
        c.support().superResolution = {UpscaleUnsupportedReason::DriverOutOfDate, "ErrorDriverOutOfDate"};
        checkOnlyWarning(c, "The upscaler is on but DLSS is not available, so it stays off: the NVIDIA driver is too old");
        c.state.support.reset();
        checkOnlyWarning(c, "The upscaler is on but DLSS is not available, so it stays off: DLSS is not supported on "
                            "this GPU or driver");
    }

    SUBCASE("Frame Generation requested but unsupported, with DLSS running")
    {
        Case c = frameGenRunning();
        c.status().dlssGSupported = false;
        c.status().frameGenActive = false;
        c.status().reflexActive = false;
        c.support().frameGeneration = {UpscaleUnsupportedReason::AdapterNotSupported, "ErrorAdapterNotSupported"};
        checkOnlyWarning(c, "Frame Generation is not available, so it stays off: this GPU does not support it");
    }

    SUBCASE("Frame Generation unsupported and the upscaler off: only the cause that cannot be changed is named")
    {
        Case c = supportedMachine();
        c.live.frameGen.enabled = true;
        c.status().dlssGSupported = false;
        c.support().frameGeneration = {UpscaleUnsupportedReason::AdapterNotSupported, "ErrorAdapterNotSupported"};
        checkOnlyWarning(c, "Frame Generation is not available");
    }

    SUBCASE("Frame Generation requested without DLSS")
    {
        Case c = supportedMachine();
        c.live.frameGen.enabled = true;
        checkOnlyWarning(c, "postProcess.frameGen is on but stays off until DLSS runs");
    }

    SUBCASE("Frame Generation refused by Streamline")
    {
        Case c = frameGenRunning();
        c.live.frameGen.numFramesToGenerate = 3;
        c.status().frameGenActive = false;
        c.status().reflexActive = false;
        checkOnlyWarning(c, "Streamline refused Frame Generation");
    }

    SUBCASE("Reflex requested but unsupported")
    {
        Case c = supportedMachine();
        c.live.reflex.enabled = true;
        c.status().reflexSupported = false;
        c.support().reflex = {UpscaleUnsupportedReason::ValidationWrapsHandles, "Ok"};
        checkOnlyWarning(c, "Reflex is not available, so it stays off: the Vulkan validation layer wraps handles");
        c.state.support.reset();
        checkOnlyWarning(c, "Reflex is not available, so it stays off: it is not supported on this GPU or driver");
        // It does not run at all, so the text about running as On stays away.
        c.live.reflex.mode = ReflexMode::Off;
        checkOnlyWarning(c, "Reflex is not available");
    }

    SUBCASE("Reflex refused by Streamline")
    {
        Case c = supportedMachine();
        c.live.reflex.enabled = true;
        checkOnlyWarning(c, "Streamline refused Reflex");
    }

    SUBCASE("Reflex enabled with the mode Off")
    {
        Case c = supportedMachine();
        c.live.reflex.enabled = true;
        c.live.reflex.mode = ReflexMode::Off;
        c.status().reflexActive = true;
        c.status().reflexMode = ReflexMode::On;
        checkOnlyWarning(c, "postProcess.reflex.mode is Off but enabled is true: Reflex runs as On");
    }
}

TEST_CASE("mcp upscaler report: VK-1941 Ray Reconstruction names its cause")
{
    Case c = frameGenRunning();
    c.live.reflex.enabled = true; // so that Frame Generation does not force it, which has its own warning
    c.live.reflex.mode = ReflexMode::On;
    REQUIRE(c.warnings().empty());

    SUBCASE("requested but unsupported, with DLSS running")
    {
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRSupported = false;
        c.support().rayReconstruction = {UpscaleUnsupportedReason::DriverOutOfDate, "ErrorDriverOutOfDate"};
        checkOnlyWarning(c, "Ray Reconstruction is not available, so DLSS runs without it: the NVIDIA driver is too old");
        const nlohmann::json report = c.json()["rayReconstruction"];
        CHECK(report["supported"] == false);
        CHECK(report["requested"] == true);
        CHECK(contains(report["unsupportedReason"].get<std::string>(), "ErrorDriverOutOfDate"));
        CHECK(c.json()["dlssUnsupportedReason"].is_null());

        c.state.support.reset();
        checkOnlyWarning(c, "Ray Reconstruction is not available, so DLSS runs without it: it is not supported on this "
                            "GPU or driver");
    }

    SUBCASE("supported, but it fell back to DLSS")
    {
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRFallback = true;
        c.results().rayReconstruction = "ErrorMissingInputParameter";
        checkOnlyWarning(c, "Ray Reconstruction could not run (ErrorMissingInputParameter), so standard DLSS runs");
        CHECK(c.json()["rayReconstruction"]["fallback"] == true);
        CHECK(c.json()["rayReconstruction"]["refusal"] == "ErrorMissingInputParameter");
    }

    SUBCASE("requested while DLSS is off: only the reasons for DLSS matter")
    {
        c = supportedMachine();
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRSupported = false;
        CHECK(c.warnings().empty());
    }

    SUBCASE("not requested")
    {
        c.status().dlssRRSupported = false;
        CHECK(c.warnings().empty());
    }

    SUBCASE("it runs")
    {
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRActive = true;
        CHECK(c.warnings().empty());
        CHECK(c.json()["rayReconstruction"]["active"] == true);
    }
}

TEST_CASE("mcp upscaler report: VK-1986 a refusal names Streamline's result, and only the causes that apply")
{
    Case c = frameGenRunning();
    c.live.reflex.enabled = true;
    c.live.reflex.mode = ReflexMode::On;
    REQUIRE(c.warnings().empty());

    SUBCASE("Frame Generation")
    {
        c.status().frameGenActive = false;
        c.results().frameGeneration = "ErrorInvalidParameter";
        checkOnlyWarning(c, "Streamline refused Frame Generation (ErrorInvalidParameter); see logs_read");
        CHECK(c.json()["frameGen"]["refusal"] == "ErrorInvalidParameter");

        c.live.frameGen.numFramesToGenerate = 3;
        checkOnlyWarning(c, "Streamline refused Frame Generation (ErrorInvalidParameter); numFramesToGenerate above 1 "
                            "needs an RTX 50 series GPU; see logs_read");

        c.live.frameGen.numFramesToGenerate = 1;
        c.live.reflex.enabled = false;
        c.status().reflexActive = false;
        c.status().reflexSupported = false;
        checkOnlyWarning(c, "Streamline refused Frame Generation (ErrorInvalidParameter); it needs Reflex, which is not "
                            "available; see logs_read");
    }

    SUBCASE("Frame Generation without DLSS: the engine does not ask, so an old answer is not repeated")
    {
        c.live.upscale.enabled = false;
        c.status().activeMode = UpscaleMode::Off;
        c.status().frameGenActive = false;
        c.results().frameGeneration = "ErrorInvalidParameter";
        checkOnlyWarning(c, "postProcess.frameGen is on but stays off until DLSS runs");
        CHECK(c.json()["frameGen"]["refusal"].is_null());
    }

    SUBCASE("Reflex")
    {
        c.status().frameGenActive = false;
        c.live.frameGen.enabled = false;
        c.status().reflexActive = false;
        c.results().reflex = "ErrorReflexAPI";
        checkOnlyWarning(c, "Streamline refused Reflex (ErrorReflexAPI); see logs_read");
        CHECK(c.json()["reflex"]["refusal"] == "ErrorReflexAPI");
    }

    SUBCASE("DLSS itself")
    {
        c.results().superResolution = "ErrorNGXFailed";
        checkOnlyWarning(c, "DLSS is on but Streamline refuses to run it (ErrorNGXFailed), so the image is only scaled up");
        CHECK(c.json()["dlssRefusal"] == "ErrorNGXFailed");
    }

    SUBCASE("over the video memory budget everything still runs")
    {
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRActive = true;
        c.results().overVideoMemoryBudget = true;
        checkOnlyWarning(c, "DLSS runs, but the GPU memory is over its budget, so frames can stutter (Streamline: "
                            "WarnOutOfVRAM); memory_get");
        const nlohmann::json report = c.json();
        CHECK(report["overVideoMemoryBudget"] == true);
        CHECK(report["dlssRefusal"].is_null());
        CHECK(report["rayReconstruction"]["active"] == true);
        CHECK(report["rayReconstruction"]["refusal"].is_null());
        CHECK(report["frameGen"]["active"] == true);
        CHECK(report["frameGen"]["refusal"].is_null());
    }

    SUBCASE("without the results query nothing is guessed")
    {
        c.state.results.reset();
        c.live.upscale.rayReconstruction = true;
        c.status().dlssRRFallback = true;
        c.status().frameGenActive = false;
        c.status().reflexActive = false;
        const std::vector<std::string> warnings = c.warnings();
        REQUIRE(warnings.size() == 3);
        CHECK(warnings[0] == "Ray Reconstruction could not run, so standard DLSS runs; see logs_read");
        CHECK(warnings[1] == "Streamline refused Frame Generation; see logs_read");
        CHECK(warnings[2] == "Streamline refused Reflex; see logs_read");
        const nlohmann::json report = c.json();
        for (const char* const feature : {"rayReconstruction", "frameGen", "reflex"})
        {
            CAPTURE(feature);
            REQUIRE(report[feature].contains("refusal"));
            CHECK(report[feature]["refusal"].is_null());
        }
        REQUIRE(report.contains("dlssRefusal"));
        CHECK(report["dlssRefusal"].is_null());
        REQUIRE(report.contains("overVideoMemoryBudget"));
        CHECK(report["overVideoMemoryBudget"].is_null());
    }
}

TEST_CASE("mcp upscaler report: without an upscaler service only the request is known")
{
    events::EventDispatcher::instance().clear();
    env::UpscalerState state;
    CHECK_NOTHROW(state = env::queryUpscalerState());
    CHECK_FALSE(state.status.has_value());
    CHECK_FALSE(state.support.has_value());
    CHECK_FALSE(state.results.has_value());

    ::postprocess::PostProcessSettings live;
    live.upscale.enabled = true;
    live.upscale.mode = UpscaleMode::DLSS;
    live.upscale.quality = UpscaleQuality::Native;
    CHECK(env::upscalerJson(live, state) == nlohmann::json{{"requested", true}, {"quality", "Native"}, {"status", nullptr}});
    CHECK(env::upscalerWarnings(live, state).empty());
    CHECK(env::upscalerActive(live, state));
    live.upscale.enabled = false;
    CHECK_FALSE(env::upscalerActive(live, state));
}

TEST_CASE("upscale support: a feature Streamline accepts but the engine switched off is the validation layer's fault")
{
    using ::postprocess::upscaleFeatureSupport;
    CHECK(upscaleFeatureSupport(true, UpscaleUnsupportedReason::None, "Ok").reason == UpscaleUnsupportedReason::None);
    CHECK(upscaleFeatureSupport(false, UpscaleUnsupportedReason::None, "Ok").reason ==
          UpscaleUnsupportedReason::ValidationWrapsHandles);

    const UpscaleFeatureSupport refused =
        upscaleFeatureSupport(false, UpscaleUnsupportedReason::HardwareSchedulingOff, "ErrorOSDisabledHWS");
    CHECK(refused.reason == UpscaleUnsupportedReason::HardwareSchedulingOff);
    CHECK(refused.streamlineResult == "ErrorOSDisabledHWS");

    // The text shared by the tools, the log and the Post Process window blames the GPU only when Streamline did.
    using ::postprocess::upscaleUnsupportedText;
    CHECK(upscaleUnsupportedText({UpscaleUnsupportedReason::None, "Ok"}).empty());
    CHECK(upscaleUnsupportedText(refused) ==
          "Windows hardware-accelerated GPU scheduling is off; turn it on in the Windows graphics settings and restart "
          "the PC (Streamline: ErrorOSDisabledHWS)");
    CHECK(upscaleUnsupportedText({UpscaleUnsupportedReason::AdapterNotSupported, ""}) == "this GPU does not support it");
    CHECK(upscaleUnsupportedText({UpscaleUnsupportedReason::Other, "ErrorNVAPI"}) == "Streamline answered ErrorNVAPI");
    CHECK(upscaleUnsupportedText({}) == "NVIDIA Streamline did not start");

    // Before the engine filled it, nothing claims to be supported.
    CHECK(UpscaleSupport{}.frameGeneration.reason == UpscaleUnsupportedReason::StreamlineUnavailable);
}

TEST_CASE("upscale support: the engine fills every reason, and the Post Process window words none by hand")
{
    const std::string manager = compactSource(fs::path("VFEngine") / "graphics" / "render" / "upscaling" / "UpscaleManager.cpp");
    const std::string window = compactSource(fs::path("VFEngine") / "editor" / "windows" / "config" / "PostProcessConfigWindow.cpp");
    for (const std::string feature : {"superResolution", "frameGeneration", "reflex", "rayReconstruction"})
    {
        CAPTURE(feature);
        CHECK(manager.find("featureSupport." + feature + "=::postprocess::upscaleFeatureSupport(") != std::string::npos);
        if (feature != "superResolution") // the window shows DLSS itself only as supported or not
        {
            CHECK(window.find("getUpscaleSupport()." + feature) != std::string::npos);
        }
    }
    CHECK(window.find("notsupportedonthisGPU") == std::string::npos);

    // VK-1986: a refusal is Streamline's own result, never a cause written by hand.
    CHECK(window.find("GetUpscaleResultsQuery") != std::string::npos);
    CHECK(window.find("missingG-buffer") == std::string::npos);
    for (const std::string feature : {"superResolution", "frameGeneration", "rayReconstruction"})
    {
        CAPTURE(feature);
        CHECK(window.find("results." + feature) != std::string::npos);
    }
    // An old answer is no refusal: the window asks the function that the MCP report uses, about the settings the engine
    // has and not about its own unsaved ones.
    CHECK(window.find("constboolrequested=dispatcher.query(events::postprocess::GetPostProcessSettingsQuery{})"
                      ".frameGen.enabled;if(services::frameGenRefused(status,requested)&&"
                      "!results.frameGeneration.empty())") != std::string::npos);
}

TEST_CASE("upscale status: VK-1986 Frame Generation counts as refused only while the engine asks for it")
{
    services::UpscaleStatus status;
    status.dlssGSupported = true;
    status.activeMode = UpscaleMode::DLSS;
    CHECK(services::frameGenRefused(status, true));
    CHECK_FALSE(services::frameGenRefused(status, false));

    SUBCASE("it runs") { status.frameGenActive = true; }
    SUBCASE("it is not supported") { status.dlssGSupported = false; }
    SUBCASE("DLSS is off") { status.activeMode = UpscaleMode::Off; }
    CHECK_FALSE(services::frameGenRefused(status, true));
}

TEST_CASE("upscale status: the adapter reports the swapchain's sizes on every GPU")
{
    // PostProcessAdapter needs Vulkan, which Tests does not build: the sizes must be filled outside the block that
    // needs an UpscaleManager, from the extents the render targets are created with.
    const std::string code =
        compactSource(fs::path("VFEngine") / "core" / "adapters" / "render" / "PostProcessAdapter.cpp");
    const size_t start = code.find("PostProcessAdapter::getUpscaleStatus()");
    REQUIRE(start != std::string::npos);
    const size_t render = code.find("getSwapchainExtent()", start);
    const size_t display = code.find("getDisplayExtent()", start);
    const size_t managerBlock = code.find("if(mgr)", start);
    REQUIRE(render != std::string::npos);
    REQUIRE(display != std::string::npos);
    REQUIRE(managerBlock != std::string::npos);
    CHECK(render < managerBlock);
    CHECK(display < managerBlock);
    CHECK(code.find("getResolutionManager()", start) == std::string::npos);
}
