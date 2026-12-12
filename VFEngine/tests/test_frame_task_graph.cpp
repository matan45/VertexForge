#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>: no std::min / std::max here

#include <impl/threading/FrameTaskGraph.hpp>
#include <threading/JobSystem.hpp>
#include <threading/TaskProfiler.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

// VK-1820: the scene update (loads, clears, Play->Stop restores, incremental steps) ran as the "Scene" root task of
// the frame graph, beside the other roots (Plugins, AssetLifecycle, WorldSector, Input, WindowState, Destruction).
// RTSGameplay's fog-of-war view created its EnTT pool in the same frame as the startup load created the
// NavmeshObstacle pool, and the registry's pool map reallocated under the other thread: an access violation at
// startup. The scene update is now FrameTaskGraph's exclusive "Scene" stage: execute() runs it inline on the main
// thread before it starts any task. These checks pin that contract on FrameTaskGraph itself, and pin as source text
// that both hosts (Editor and Runtime, which need Vulkan and a window) register Scene as that stage.

namespace
{
    namespace fs = std::filesystem;

    // Brings the process-wide JobSystem up for one test case only (as test_jobsystem.cpp does): other test files
    // expect it uninitialised, so that submit() runs inline.
    struct JobScope
    {
        JobScope() { threading::JobSystem::instance().init(); }
        ~JobScope() { threading::JobSystem::instance().shutdown(); }
    };

    // Turns the process-wide task profiler on for one test case and restores its previous state (disabling it also
    // clears its history).
    struct ProfilerScope
    {
        bool wasEnabled = threading::TaskProfiler::instance().isEnabled();
        ProfilerScope() { threading::TaskProfiler::instance().setEnabled(true); }
        ~ProfilerScope() { threading::TaskProfiler::instance().setEnabled(wasEnabled); }
    };

    struct StageProbe
    {
        std::atomic<int> stageRuns{0};
        std::atomic<int> expectedStageRuns{0};
        std::atomic<bool> inStage{false};
        std::atomic<int> overlaps{0};
        std::atomic<int> stageOffMainThread{0};
    };

    struct TaskSeen
    {
        std::atomic<int> runs{0};
        std::atomic<int> sawStaleStage{0};
    };

    // What a task sees when it runs: the stage must not be running, and it must already have run this frame.
    void observe(StageProbe& probe, TaskSeen& seen)
    {
        if (probe.inStage.load())
            probe.overlaps.fetch_add(1);
        if (probe.stageRuns.load() != probe.expectedStageRuns.load())
            seen.sawStaleStage.fetch_add(1);
        seen.runs.fetch_add(1);
    }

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
}

TEST_SUITE("FrameTaskGraph")
{
    TEST_CASE("exclusive stage: runs once per execute, on the main thread, before every task starts")
    {
        JobScope jobScope;
        const auto mainThreadId = std::this_thread::get_id();

        StageProbe probe;
        TaskSeen root;
        TaskSeen pinned;
        TaskSeen dependent;

        services::FrameTaskGraph graph;
        graph.addExclusiveStage("Scene", [&probe, mainThreadId]() {
            if (std::this_thread::get_id() != mainThreadId || !threading::JobSystem::instance().isMainThread())
                probe.stageOffMainThread.fetch_add(1);
            probe.inStage.store(true);
            // Long enough that a task running beside the stage (the VK-1820 schedule) would be caught.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            probe.stageRuns.fetch_add(1);
            probe.inStage.store(false);
        });
        graph.addTask("Root", [&probe, &root]() { observe(probe, root); });
        graph.addTask("Pinned", [&probe, &pinned]() { observe(probe, pinned); },
                      threading::JobPriority::NORMAL, /*mainThread=*/true);
        graph.addTask("Dependent", [&probe, &dependent]() { observe(probe, dependent); });
        graph.addDependency("Dependent", "Root");
        REQUIRE(graph.compile());

        constexpr int frames = 5;
        for (int frame = 1; frame <= frames; ++frame)
        {
            probe.expectedStageRuns.store(frame);
            graph.execute();
            CHECK(probe.stageRuns.load() == frame);
        }

        CHECK(probe.overlaps.load() == 0);
        CHECK(probe.stageOffMainThread.load() == 0);
        for (const TaskSeen* seen : {&root, &pinned, &dependent})
        {
            CHECK(seen->runs.load() == frames);
            CHECK(seen->sawStaleStage.load() == 0);
        }
    }

    TEST_CASE("exclusive stage: profiled as a thread-0 entry ahead of every task, and outside the DAG")
    {
        JobScope jobScope;
        ProfilerScope profilerScope;

        services::FrameTaskGraph graph;
        graph.addExclusiveStage("Scene", []() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); });
        graph.addTask("A", []() {});
        graph.addTask("B", []() {}, threading::JobPriority::NORMAL, /*mainThread=*/true);
        graph.addDependency("B", "A");
        REQUIRE(graph.compile());
        graph.execute();

        const threading::FrameProfileSnapshot& profile = graph.getLatestProfile();
        CHECK(profile.entries.size() == 3);

        const threading::TaskProfileEntry* stage = nullptr;
        size_t stageEntries = 0;
        for (const auto& entry : profile.entries)
        {
            if (entry.name == "Scene")
            {
                stage = &entry;
                ++stageEntries;
            }
        }
        REQUIRE(stage != nullptr);
        CHECK(stageEntries == 1);
        CHECK(stage->threadId == 0u);
        CHECK(stage->endTimeNs > stage->startTimeNs);

        for (const auto& entry : profile.entries)
        {
            if (entry.name == "Scene")
                continue;
            CAPTURE(entry.name);
            CHECK(entry.endTimeNs > 0u);
            CHECK(stage->endTimeNs <= entry.startTimeNs);
        }
        CHECK(profile.frameDurationNs >= stage->endTimeNs - stage->startTimeNs);

        const std::vector<std::string>& names = graph.getTaskNames();
        CHECK(names.size() == 2);
        CHECK(std::find(names.begin(), names.end(), "Scene") == names.end());
    }

    TEST_CASE("exclusive stage: a name shared with a task or another stage refuses to compile, and nothing runs")
    {
        SUBCASE("stage and task")
        {
            int stageRuns = 0;
            int taskRuns = 0;
            services::FrameTaskGraph graph;
            graph.addExclusiveStage("Scene", [&stageRuns]() { ++stageRuns; });
            graph.addTask("Scene", [&taskRuns]() { ++taskRuns; });
            CHECK_FALSE(graph.compile());
            graph.execute(); // no compiled graph: execute() runs nothing, the stage included
            CHECK(stageRuns == 0);
            CHECK(taskRuns == 0);
        }

        SUBCASE("two stages")
        {
            services::FrameTaskGraph graph;
            graph.addExclusiveStage("Scene", []() {});
            graph.addExclusiveStage("Scene", []() {});
            graph.addTask("A", []() {});
            CHECK_FALSE(graph.compile());
        }
    }

    TEST_CASE("exclusive stage: a dependency naming it is dropped (it already runs first) and the graph compiles")
    {
        JobScope jobScope;

        std::atomic<int> ticket{0};
        std::atomic<int> stageTicket{-1};
        std::atomic<int> taskTicket{-1};

        services::FrameTaskGraph graph;
        graph.addExclusiveStage("Scene", [&]() { stageTicket.store(ticket.fetch_add(1)); });
        graph.addTask("A", [&]() { taskTicket.store(ticket.fetch_add(1)); });
        graph.addDependency("A", "Scene");
        REQUIRE(graph.compile());
        graph.execute();

        CHECK(stageTicket.load() == 0);
        CHECK(taskTicket.load() == 1);
    }

    TEST_CASE("VK-1820: the Editor and Runtime graphs register Scene as the exclusive stage, never as a task")
    {
        for (const char* file : {"VFEngine/editor/handlers/EditorFrameTaskGraph.cpp",
                                 "VFEngine/runtime/handlers/RuntimeHandler.cpp"})
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            CHECK(countOccurrences(code,
                      "addExclusiveStage(\"Scene\",[this](){if(sceneService)sceneService->update();});") == 1);
            CHECK(code.find("addTask(\"Scene\"") == std::string::npos);
            CHECK(code.find("addDependency(\"Scene\"") == std::string::npos);
            CHECK(code.find(",\"Scene\")") == std::string::npos);
        }
    }
}
