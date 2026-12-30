#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <postprocess/PostProcessTypes.hpp>
#include <render/upscaling/FrameGenDecision.hpp>
#include <render/upscaling/ReflexRequestGate.hpp>

#include <cctype>
#include <filesystem>
#include <string>

// VK-1810: a full post-process apply sent the Frame Generation off request only when its own checkbox was cleared.
// Turning upscaling off with the checkbox still set (the editor hides the checkbox then) sent nothing, so Streamline
// kept DLSS-G on without DLSS frames to generate from, and Reflex stayed forced On. The decision is now a pure
// function: Frame Generation runs only on top of DLSS SR and is switched off whenever DLSS SR is not active. The
// controller needs Vulkan and Streamline, which Tests does not build against, so its call sites are pinned as source
// text.

using postprocess::ReflexMode;
using postprocess::ReflexSettings;
using render::upscaling::FrameGenAction;
using render::upscaling::ReflexRequest;
using render::upscaling::effectiveReflexFor;
using render::upscaling::frameGenActionFor;
using render::upscaling::reflexRequestFor;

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

    ReflexSettings reflexSettings(bool enabled, ReflexMode mode)
    {
        ReflexSettings settings{};
        settings.enabled = enabled;
        settings.mode = mode;
        return settings;
    }
}

TEST_SUITE("FrameGenDecision")
{
    TEST_CASE("Frame Generation is applied only on top of DLSS SR, and switched off otherwise while it is active")
    {
        // (requested, dlssSRActive, frameGenActive)
        static_assert(frameGenActionFor(true, true, false) == FrameGenAction::Apply);
        static_assert(frameGenActionFor(true, true, true) == FrameGenAction::Apply);
        // VK-1810: upscaling turned off while the Frame Generation checkbox is still set.
        static_assert(frameGenActionFor(true, false, true) == FrameGenAction::SwitchOff);
        static_assert(frameGenActionFor(true, false, false) == FrameGenAction::Keep);
        // The checkbox cleared, with or without DLSS SR.
        static_assert(frameGenActionFor(false, true, true) == FrameGenAction::SwitchOff);
        static_assert(frameGenActionFor(false, false, true) == FrameGenAction::SwitchOff);
        static_assert(frameGenActionFor(false, true, false) == FrameGenAction::Keep);
        static_assert(frameGenActionFor(false, false, false) == FrameGenAction::Keep);

        CHECK(frameGenActionFor(true, false, true) == FrameGenAction::SwitchOff);
        // Upscaling turned back on with the checkbox still set: Frame Generation comes back.
        CHECK(frameGenActionFor(true, true, false) == FrameGenAction::Apply);
    }

    TEST_CASE("Reflex is forced On only while Frame Generation is active and the user left it off")
    {
        const ReflexSettings userOff = reflexSettings(false, ReflexMode::On);
        const ReflexSettings forced = effectiveReflexFor(userOff, true);
        CHECK(forced.enabled);
        CHECK(forced.mode == ReflexMode::On);
        CHECK(reflexRequestFor(forced) == ReflexRequest::On);
        CHECK(reflexRequestFor(effectiveReflexFor(reflexSettings(false, ReflexMode::Off), true)) == ReflexRequest::On);

        // VK-1810: once Frame Generation is off, the user's own setting applies again.
        const ReflexSettings followed = effectiveReflexFor(userOff, false);
        CHECK_FALSE(followed.enabled);
        CHECK(reflexRequestFor(followed) == ReflexRequest::Off);

        // A user who enabled Reflex keeps their mode, with or without Frame Generation.
        const ReflexSettings boost = reflexSettings(true, ReflexMode::OnBoost);
        CHECK(reflexRequestFor(effectiveReflexFor(boost, true)) == ReflexRequest::OnBoost);
        CHECK(reflexRequestFor(effectiveReflexFor(boost, false)) == ReflexRequest::OnBoost);
        CHECK(reflexRequestFor(effectiveReflexFor(reflexSettings(true, ReflexMode::On), false)) == ReflexRequest::On);

        // VK-1821: enabled with the mode Off runs as On, and the settings say so (the status copies their mode).
        for (const bool frameGenActive : {false, true})
        {
            CAPTURE(frameGenActive);
            const ReflexSettings modeOff = effectiveReflexFor(reflexSettings(true, ReflexMode::Off), frameGenActive);
            CHECK(modeOff.enabled);
            CHECK(modeOff.mode == ReflexMode::On);
        }
        // Not enabled stays off, whatever its mode.
        CHECK_FALSE(effectiveReflexFor(reflexSettings(false, ReflexMode::Off), false).enabled);
    }

    TEST_CASE("applyPostProcessSettings follows the decision, Frame Generation before Reflex")
    {
        const std::string code =
            compactSource(fs::path("VFEngine") / "graphics" / "controllers" / "OffScreenControllerSettings.cpp");
        const std::string apply = bodyOf(code, "voidOffScreenController::applyPostProcessSettings(",
                                         "voidOffScreenController::applyWeatherPostProcess(");

        const size_t decide = apply.find(
            "switch(render::upscaling::frameGenActionFor(settings.frameGen.enabled,dlssSRActive,"
            "upscaleManager->isFrameGenActive()))");
        const size_t applyOn = apply.find("caserender::upscaling::FrameGenAction::Apply:");
        const size_t switchOff = apply.find(
            "caserender::upscaling::FrameGenAction::SwitchOff:"
            "upscaleManager->applyFrameGenSettings(postprocess::FrameGenSettings{},0,0,0,0,0);");
        const size_t keep = apply.find("caserender::upscaling::FrameGenAction::Keep:break;");
        const size_t reflex = apply.find(
            "upscaleManager->applyReflexSettings(render::upscaling::effectiveReflexFor(settings.reflex,"
            "upscaleManager->isFrameGenActive()));");
        REQUIRE(decide != std::string::npos);
        REQUIRE(applyOn != std::string::npos);
        REQUIRE(switchOff != std::string::npos);
        REQUIRE(keep != std::string::npos);
        REQUIRE(reflex != std::string::npos);
        CHECK(decide < applyOn);
        CHECK(decide < switchOff);
        // DLSS-G requires Reflex: Frame Generation is decided first, and Reflex follows what it ended up as.
        CHECK(applyOn < reflex);
        CHECK(switchOff < reflex);
        CHECK(countOccurrences(apply, "applyFrameGenSettings(") == 2);
        CHECK(countOccurrences(apply, "applyReflexSettings(") == 1);

        // The old off condition, which missed "upscaling off, checkbox still set".
        CHECK(apply.find("!settings.frameGen.enabled&&upscaleManager->isFrameGenActive()") == std::string::npos);

        // The Reflex-unavailable warning: only when Frame Generation could run, and once per episode.
        CHECK(apply.find("constboolframeGenBlockedByReflex=settings.frameGen.enabled&&dlssSRActive"
                         "&&!upscaleManager->isFrameGenActive()&&!upscaleManager->isReflexSupported();")
              != std::string::npos);
        CHECK(apply.find("if(frameGenBlockedByReflex&&!frameGenReflexWarningLogged)") != std::string::npos);
        CHECK(apply.find("frameGenReflexWarningLogged=frameGenBlockedByReflex;") != std::string::npos);

        // The per-frame weather write never touches Frame Generation or Reflex (VK-1804).
        const std::string weather = bodyOf(code, "voidOffScreenController::applyWeatherPostProcess(",
                                           "voidOffScreenController::retryPendingVolumetricFog(");
        CHECK(weather.find("applyFrameGenSettings(") == std::string::npos);
        CHECK(weather.find("applyReflexSettings(") == std::string::npos);
    }
}
