#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include <render/postprocess/FocusSmoothing.hpp>

#include <cctype>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>

// VK-1674: the depth-of-field focus is pulled over real time. It used the camera time, which follows the time scale: a
// pull slowed with the game, and a frozen game snapped the focus.

using render::postprocess::maxFocusStepSeconds;
using render::postprocess::stepFocusDistance;

TEST_SUITE("FocusSmoothing")
{
    TEST_CASE("VK-1674: a focus pull takes the same time at any frame rate")
    {
        const float from = 2.0f;
        const float to = 30.0f;
        const float smoothing = 5.0f;
        const float expected = to + (from - to) * std::exp(-smoothing * 0.5f); // after half a second

        for (const int framesPerSecond : {30, 60, 144, 1000})
        {
            CAPTURE(framesPerSecond);
            float focus = from;
            float previous = from;
            for (int frame = 0; frame < framesPerSecond / 2; ++frame)
            {
                focus = stepFocusDistance(focus, to, smoothing, 1.0f / static_cast<float>(framesPerSecond));
                CHECK(focus >= previous);
                CHECK(focus <= to);
                previous = focus;
            }
            CHECK(focus == doctest::Approx(expected).epsilon(0.001));
        }
    }

    TEST_CASE("No time passed: the focus stays where it is")
    {
        CHECK(stepFocusDistance(2.0f, 30.0f, 5.0f, 0.0f) == 2.0f);
        CHECK(stepFocusDistance(2.0f, 30.0f, 5.0f, -0.1f) == 2.0f);
    }

    TEST_CASE("A long gap or a bad value snaps to the target")
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float infinity = std::numeric_limits<float>::infinity();
        CHECK(stepFocusDistance(2.0f, 30.0f, 5.0f, maxFocusStepSeconds) == 30.0f); // the first step passes this
        CHECK(stepFocusDistance(2.0f, 30.0f, 0.1f, 3600.0f) == 30.0f);
        CHECK(stepFocusDistance(2.0f, 30.0f, 5.0f, nan) == 30.0f);
        CHECK(stepFocusDistance(nan, 30.0f, 5.0f, 0.016f) == 30.0f);
        CHECK(stepFocusDistance(infinity, 30.0f, 5.0f, 0.016f) == 30.0f);
    }

    TEST_CASE("VK-1674: the effect steps its own steady clock, never the camera time")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        std::string code = repo_scan::stripComments(repo_scan::readFile(
            *root / "VFEngine" / "graphics" / "render" / "postprocess" / "effects" / "DepthOfFieldEffect.cpp"));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });

        CHECK(code.find("camInfo.time") == std::string::npos);
        CHECK(code.find("engineTime::") == std::string::npos);
        CHECK(code.find("std::chrono::steady_clock::now()") != std::string::npos);
        CHECK(code.find("smoothedFocalDistance=stepFocusDistance(smoothedFocalDistance,targetFocal,"
                        "currentFocusSmoothing,seconds);") != std::string::npos);
    }
}
