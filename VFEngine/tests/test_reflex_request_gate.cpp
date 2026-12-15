#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <postprocess/PostProcessTypes.hpp>
#include <render/upscaling/ReflexRequestGate.hpp>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1804: every full post-process apply ends in UpscaleManager::applyReflexSettings, which used to
// call slReflexSetOptions and write an INFO log line each time, even when nothing had changed. The
// gate lets only a request that differs from the one Streamline last accepted through. UpscaleManager.cpp
// needs the Streamline SDK, which Tests does not build against, so the decision is pinned here and the
// call site is pinned as source text.

using postprocess::ReflexMode;
using postprocess::ReflexSettings;
using render::upscaling::ReflexRequest;
using render::upscaling::ReflexRequestGate;
using render::upscaling::reflexRequestFor;

namespace
{
    namespace fs = std::filesystem;

    // UpscaleManager.cpp without comments and without any whitespace, so the checks survive reformatting.
    std::string compactUpscaleManagerSource()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / "render" / "upscaling" / "UpscaleManager.cpp";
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
}

TEST_SUITE("ReflexRequestGate")
{
    TEST_CASE("UpscaleManager reaches slReflexSetOptions and its log line only through the gate")
    {
        const std::string code = compactUpscaleManagerSource();

        const std::string askGate = "if(!reflexRequestGate.shouldSend(request))return;";
        const std::string send = "slReflexSetOptions(";
        const std::string recordOutcome = "if(reflexRequestGate.record(request,result==sl::Result::eOk))";
        const std::string logLine = "vfLogInfo(\"StreamlineReflex:mode=";

        // One call site each: a second, ungated slReflexSetOptions would bring the per-apply call back.
        CHECK(countOccurrences(code, send) == 1);
        CHECK(countOccurrences(code, askGate) == 1);
        CHECK(countOccurrences(code, recordOutcome) == 1);
        CHECK(countOccurrences(code, logLine) == 1);
        CHECK(code.find("constReflexRequestrequest=reflexRequestFor(settings);") != std::string::npos);

        // In this order inside applyReflexSettings: ask the gate, send, record the outcome, log.
        const size_t function = code.find("voidUpscaleManager::applyReflexSettings(");
        const size_t gateAt = code.find(askGate);
        const size_t sendAt = code.find(send);
        const size_t recordAt = code.find(recordOutcome);
        const size_t logAt = code.find(logLine);
        REQUIRE(function != std::string::npos);
        REQUIRE(gateAt != std::string::npos);
        REQUIRE(sendAt != std::string::npos);
        REQUIRE(recordAt != std::string::npos);
        REQUIRE(logAt != std::string::npos);
        CHECK(function < gateAt);
        CHECK(gateAt < sendAt);
        CHECK(sendAt < recordAt);
        CHECK(recordAt < logAt);

        // The unsupported branch forgets the accepted request, so Reflex is sent again once it is supported.
        CHECK(countOccurrences(code, "reflexRequestGate.reset();") == 1);
        const size_t resetAt = code.find("reflexRequestGate.reset();");
        REQUIRE(resetAt != std::string::npos);
        CHECK(function < resetAt);
        CHECK(resetAt < gateAt);
    }

    TEST_CASE("a disabled Reflex is Off whatever its mode says")
    {
        static_assert(reflexRequestFor(ReflexSettings{false, ReflexMode::OnBoost}) == ReflexRequest::Off);

        CHECK(reflexRequestFor(ReflexSettings{}) == ReflexRequest::Off);
        CHECK(reflexRequestFor(ReflexSettings{false, ReflexMode::Off}) == ReflexRequest::Off);
        CHECK(reflexRequestFor(ReflexSettings{false, ReflexMode::On}) == ReflexRequest::Off);
        CHECK(reflexRequestFor(ReflexSettings{false, ReflexMode::OnBoost}) == ReflexRequest::Off);
    }

    TEST_CASE("an enabled Reflex is OnBoost only for the boost mode")
    {
        static_assert(reflexRequestFor(ReflexSettings{true, ReflexMode::OnBoost}) == ReflexRequest::OnBoost);
        static_assert(reflexRequestFor(ReflexSettings{true, ReflexMode::On}) == ReflexRequest::On);

        CHECK(reflexRequestFor(ReflexSettings{true, ReflexMode::On}) == ReflexRequest::On);
        CHECK(reflexRequestFor(ReflexSettings{true, ReflexMode::OnBoost}) == ReflexRequest::OnBoost);
        // Enabled with mode Off was always sent as plain low latency.
        CHECK(reflexRequestFor(ReflexSettings{true, ReflexMode::Off}) == ReflexRequest::On);
    }

    TEST_CASE("the first request is sent, whatever it is")
    {
        const ReflexRequestGate gate{};
        CHECK(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK(gate.shouldSend(ReflexRequest::OnBoost));
    }

    TEST_CASE("an accepted request is logged once and not sent again")
    {
        ReflexRequestGate gate;
        CHECK(gate.record(ReflexRequest::On, true));

        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On)); // asking does not change the answer
        CHECK(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.shouldSend(ReflexRequest::OnBoost));
    }

    TEST_CASE("a change is sent and logged, and becomes the accepted request")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);

        REQUIRE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.record(ReflexRequest::OnBoost, true));

        CHECK_FALSE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.shouldSend(ReflexRequest::On));

        // Shutdown switches an active Reflex off: Off differs from the accepted mode, so it is sent.
        CHECK(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.record(ReflexRequest::Off, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::Off));
    }

    TEST_CASE("a refused request is logged once and keeps being sent")
    {
        ReflexRequestGate gate;
        CHECK(gate.record(ReflexRequest::On, false));
        CHECK(gate.shouldSend(ReflexRequest::On));

        CHECK_FALSE(gate.record(ReflexRequest::On, false));
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK_FALSE(gate.record(ReflexRequest::On, false));
        CHECK(gate.shouldSend(ReflexRequest::On));
    }

    TEST_CASE("a different refused request is logged again")
    {
        ReflexRequestGate gate;
        CHECK(gate.record(ReflexRequest::On, false));
        CHECK(gate.record(ReflexRequest::OnBoost, false));
        CHECK_FALSE(gate.record(ReflexRequest::OnBoost, false));
        CHECK(gate.record(ReflexRequest::On, false)); // differs from the failure logged last
    }

    TEST_CASE("a refusal forgets the accepted request")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);
        REQUIRE_FALSE(gate.shouldSend(ReflexRequest::On));

        CHECK(gate.record(ReflexRequest::OnBoost, false));

        // Streamline's mode is unknown after a refusal, so even the old mode is sent again.
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.shouldSend(ReflexRequest::Off));
    }

    TEST_CASE("a success after a refusal is logged and clears the refusal")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, false);
        REQUIRE_FALSE(gate.record(ReflexRequest::On, false));

        CHECK(gate.record(ReflexRequest::On, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));

        // The refusal is forgotten: the same request failing later is logged again.
        CHECK(gate.record(ReflexRequest::On, false));
        CHECK(gate.shouldSend(ReflexRequest::On));
    }

    TEST_CASE("reset makes the same request send and log again")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);
        REQUIRE_FALSE(gate.shouldSend(ReflexRequest::On));

        gate.reset();
        CHECK(gate.shouldSend(ReflexRequest::On));

        // It forgets a refusal too.
        gate.record(ReflexRequest::OnBoost, false);
        REQUIRE_FALSE(gate.record(ReflexRequest::OnBoost, false));
        gate.reset();
        CHECK(gate.record(ReflexRequest::OnBoost, false));
    }

    // VK-1831: with VK_NV_low_latency2 (Streamline 2.14) the Reflex mode lives on the swapchain, and Streamline never
    // re-applies it to a new one. UpscaleManager::onSwapchainCreated marks the gate and sends the last request again.

    TEST_CASE("after a new swapchain the accepted request is sent again, and its success is not logged")
    {
        ReflexRequestGate gate;
        REQUIRE(gate.record(ReflexRequest::On, true));
        REQUIRE_FALSE(gate.shouldSend(ReflexRequest::On));

        gate.markSwapchainReplaced();
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK(gate.shouldSend(ReflexRequest::On)); // asking does not consume the mark
        CHECK(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.shouldSend(ReflexRequest::OnBoost));

        // The mode did not change, so the re-send writes no log line (VK-1804's quiet log).
        CHECK_FALSE(gate.record(ReflexRequest::On, true));

        // It is still the accepted request: the next identical apply is dropped again.
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));
        CHECK(gate.shouldSend(ReflexRequest::Off));
    }

    TEST_CASE("a different request after a new swapchain is sent and logged")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::Off, true);

        gate.markSwapchainReplaced();
        REQUIRE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.record(ReflexRequest::OnBoost, true));

        CHECK_FALSE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.shouldSend(ReflexRequest::Off));
    }

    TEST_CASE("a refused re-send after a new swapchain is logged once and keeps being sent")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);

        gate.markSwapchainReplaced();
        CHECK(gate.record(ReflexRequest::On, false)); // the first refusal is logged
        CHECK(gate.shouldSend(ReflexRequest::On));     // a refusal forgets the accepted request

        CHECK_FALSE(gate.record(ReflexRequest::On, false)); // the same refusal again is not
        CHECK(gate.shouldSend(ReflexRequest::On));

        // Another swapchain, refused the same way: still logged only once.
        gate.markSwapchainReplaced();
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK_FALSE(gate.record(ReflexRequest::On, false));
        CHECK(gate.shouldSend(ReflexRequest::On));

        // Nothing was accepted since, so the success that follows is logged as a new acceptance.
        CHECK(gate.record(ReflexRequest::On, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));
    }

    TEST_CASE("record consumes the swapchain mark")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);

        gate.markSwapchainReplaced();
        REQUIRE_FALSE(gate.record(ReflexRequest::On, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On)); // the next identical request is dropped again

        // Two marks before one record are one re-send.
        gate.markSwapchainReplaced();
        gate.markSwapchainReplaced();
        REQUIRE(gate.shouldSend(ReflexRequest::On));
        CHECK_FALSE(gate.record(ReflexRequest::On, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));
    }

    TEST_CASE("reset clears a pending swapchain mark")
    {
        ReflexRequestGate gate;
        gate.record(ReflexRequest::On, true);
        gate.markSwapchainReplaced();

        gate.reset();
        // Nothing is accepted after a reset, so the request is sent, and its success is a first acceptance: logged.
        CHECK(gate.shouldSend(ReflexRequest::On));
        CHECK(gate.record(ReflexRequest::On, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::On));
    }

    TEST_CASE("a swapchain mark on an empty gate: the first acceptance is logged")
    {
        ReflexRequestGate gate;
        gate.markSwapchainReplaced();

        CHECK(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.record(ReflexRequest::Off, true));
        CHECK_FALSE(gate.shouldSend(ReflexRequest::Off));
    }

    TEST_CASE("the engine's startup and resize sequence sends the mode to every swapchain and logs only changes")
    {
        ReflexRequestGate gate;

        // UpscaleManager::setVulkanDevice sends Off before any swapchain exists (VK-1830): sent and logged.
        REQUIRE(gate.shouldSend(ReflexRequest::Off));
        CHECK(gate.record(ReflexRequest::Off, true));

        // SwapChain::init creates the first swapchain: Off again, now onto the swapchain, not logged.
        gate.markSwapchainReplaced();
        REQUIRE(gate.shouldSend(ReflexRequest::Off));
        CHECK_FALSE(gate.record(ReflexRequest::Off, true));

        // The scene's post-process apply asks for Off: dropped.
        CHECK_FALSE(gate.shouldSend(ReflexRequest::Off));

        // The user turns Reflex on: sent and logged.
        REQUIRE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK(gate.record(ReflexRequest::OnBoost, true));

        // A resize recreates the swapchain: On+Boost goes to the new one, not logged.
        gate.markSwapchainReplaced();
        REQUIRE(gate.shouldSend(ReflexRequest::OnBoost));
        CHECK_FALSE(gate.record(ReflexRequest::OnBoost, true));

        // The full apply that follows the resize asks for the same mode: dropped.
        CHECK_FALSE(gate.shouldSend(ReflexRequest::OnBoost));
    }
}
