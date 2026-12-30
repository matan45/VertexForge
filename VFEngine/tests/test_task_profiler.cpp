#include <doctest.h>
#include <threading/JobSystem.hpp>
#include <threading/TaskProfiler.hpp>

#include "test_repo_scan_helpers.hpp"

#include <cstdint>
#include <string>
#include <vector>

// VK-1817: which frame an entry belongs to, and when the profiler records. The profiler is a process-wide
// singleton, so every case starts and ends with it off and empty.
namespace
{
    using threading::FrameProfileSnapshot;
    using threading::TaskProfileEntry;
    using threading::TaskProfiler;
    using threading::TaskProfilerCapture;

    TaskProfileEntry entry(const char* name, uint64_t startNs, uint64_t endNs)
    {
        TaskProfileEntry result;
        result.name = name;
        result.startTimeNs = startNs;
        result.endTimeNs = endNs;
        return result;
    }

    bool holds(const FrameProfileSnapshot& frame, const std::string& name)
    {
        for (const TaskProfileEntry& e : frame.entries)
        {
            if (e.name == name) return true;
        }
        return false;
    }

    struct ProfilerOff
    {
        TaskProfiler& profiler = TaskProfiler::instance();

        ProfilerOff() { profiler.setEnabled(false); }
        ~ProfilerOff() { profiler.setEnabled(false); }
        ProfilerOff(const ProfilerOff&) = delete;
        ProfilerOff& operator=(const ProfilerOff&) = delete;
    };
}

TEST_SUITE("TaskProfiler")
{

TEST_CASE("VK-1817: an entry appended while a frame runs belongs to that frame")
{
    ProfilerOff fix;
    fix.profiler.setEnabled(true);

    fix.profiler.beginFrame();
    fix.profiler.recordFrame({entry("Scene", 1000, 2000)});

    // The next frame gathers its animators before it is recorded.
    fix.profiler.beginFrame();
    fix.profiler.appendToLatestFrame({entry("AnimGather", 5000, 5500)});
    fix.profiler.recordFrame({entry("Scene", 4000, 5200)});

    const auto history = fix.profiler.getHistoryChronological();
    REQUIRE(history.size() == 2);
    CHECK_FALSE(holds(history[0], "AnimGather"));
    CHECK(history[0].frameDurationNs == 1000);
    CHECK(holds(history[1], "AnimGather"));
    CHECK(history[1].frameDurationNs == 1500); // 4000..5500
}

TEST_CASE("VK-1817: an entry appended after recordFrame belongs to the recorded frame")
{
    ProfilerOff fix;
    fix.profiler.setEnabled(true);

    fix.profiler.beginFrame();
    fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
    fix.profiler.appendToLatestFrame({entry("SwapchainPresent", 1800, 4000)});

    REQUIRE(fix.profiler.getHistory().size() == 1);
    CHECK(holds(fix.profiler.getLatestFrame(), "SwapchainPresent"));
    CHECK(fix.profiler.getLatestFrame().frameDurationNs == 3000); // 1000..4000

    // It is not carried into the next frame.
    fix.profiler.beginFrame();
    fix.profiler.recordFrame({entry("Scene", 5000, 6000)});
    CHECK_FALSE(holds(fix.profiler.getLatestFrame(), "SwapchainPresent"));
}

TEST_CASE("VK-1817: a capture records without touching the user's switch")
{
    ProfilerOff fix;
    fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
    CHECK(fix.profiler.getHistory().empty());

    {
        const TaskProfilerCapture outer;
        CHECK(fix.profiler.isEnabled());
        CHECK_FALSE(fix.profiler.isSwitchedOn());
        {
            const TaskProfilerCapture inner;
            fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
        }
        // The outer capture still records, and the history of the inner one is not lost.
        CHECK(fix.profiler.isEnabled());
        fix.profiler.recordFrame({entry("Scene", 3000, 4000)});
        CHECK(fix.profiler.getHistory().size() == 2);
    }

    CHECK_FALSE(fix.profiler.isEnabled());
    CHECK(fix.profiler.getHistory().empty());
}

TEST_CASE("VK-1817: the switch and a capture do not end each other")
{
    ProfilerOff fix;

    SUBCASE("switched off during a capture: it goes on")
    {
        fix.profiler.setEnabled(true);
        {
            const TaskProfilerCapture capture;
            fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
            fix.profiler.setEnabled(false);
            CHECK(fix.profiler.isEnabled());
            CHECK(fix.profiler.getHistory().size() == 1);
        }
        CHECK_FALSE(fix.profiler.isEnabled());
        CHECK(fix.profiler.getHistory().empty());
    }

    SUBCASE("a capture ends while the switch is on: the history stays")
    {
        fix.profiler.setEnabled(true);
        {
            const TaskProfilerCapture capture;
            fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
        }
        CHECK(fix.profiler.isSwitchedOn());
        CHECK(fix.profiler.getHistory().size() == 1);
    }
}

TEST_CASE("VK-1945: work timed outside the task graph has a row of its own")
{
    using threading::ProfilerLane;
    ProfilerOff fix;
    const uint32_t gather = threading::profilerLaneId(ProfilerLane::AnimGather);
    const uint32_t render = threading::profilerLaneId(ProfilerLane::RenderThread);
    CHECK(gather != render);
    const uint32_t threads = threading::JobSystem::instance().getThreadCount();
    const uint32_t firstFree = threads > 0 ? threads : 1; // row 0 is the main thread's
    CHECK(gather >= firstFree);
    CHECK(render >= firstFree);

    // The rows stay where they are: before the first frame, and after these entries were recorded themselves.
    fix.profiler.setEnabled(true);
    TaskProfileEntry present = entry("SwapchainPresent", 1000, 2000);
    present.threadId = render;
    for (int frame = 0; frame < 3; ++frame)
    {
        fix.profiler.beginFrame();
        fix.profiler.recordFrame({entry("Scene", 1000, 2000)});
        fix.profiler.appendToLatestFrame({present});
        CHECK(threading::profilerLaneId(ProfilerLane::AnimGather) == gather);
        CHECK(threading::profilerLaneId(ProfilerLane::RenderThread) == render);
    }

    const auto root = repo_scan::findRepoRoot();
    REQUIRE(root.has_value());
    for (const char* file : {"VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp",
                             "VFEngine/graphics/controllers/RenderController.cpp"})
    {
        CAPTURE(file);
        const std::string code = repo_scan::stripComments(repo_scan::readFile(*root / file));
        CHECK(code.find("profilerLaneId(") != std::string::npos);
        CHECK(code.find("getMaxThreadId") == std::string::npos);
    }
}

}
