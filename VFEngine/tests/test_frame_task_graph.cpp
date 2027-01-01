#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>: no std::min / std::max here

#include <impl/threading/FrameTaskGraph.hpp>
#include <impl/threading/FrameTaskPlan.hpp>
#include <print/Log.hpp>
#include <threading/JobSystem.hpp>
#include <threading/TaskProfiler.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// VK-1820: the scene update (loads, clears, Play->Stop restores, incremental steps) ran as the "Scene" root task of
// the frame graph, beside the other roots (Plugins, AssetLifecycle, WorldSector, Input, WindowState, Destruction).
// RTSGameplay's fog-of-war view created its EnTT pool in the same frame as the startup load created the
// NavmeshObstacle pool, and the registry's pool map reallocated under the other thread: an access violation at
// startup. The scene update is now FrameTaskGraph's exclusive "Scene" stage: execute() runs it inline on the main
// thread before it starts any task. These checks pin that contract on FrameTaskGraph itself, and pin as source text
// that both hosts (Editor and Runtime, which need Vulkan and a window) register Scene as that stage.
//
// VK-1822..1826: every task now states its RegistryAccess, and compile() refuses (logs, returns false, builds nothing)
// a graph where a Structural task is unordered with another task touching the registry, a duplicate task name, or an
// unknown dependency name (the pure check itself is pinned in test_frame_task_plan.cpp). WindowState, WorldSector and
// AssetLifecycle became exclusive stages too, the Render task is the graph's render handoff, and the editor applies a
// script-fatal Stop at the top of the frame callback.
//
// VK-1828: the Runtime runs the Destruction service too, between Plugins and VFX like the editor. Each host's graph is
// also read back from its source and checked with checkFrameTaskPlan, so a graph that would throw at startup fails here.

namespace
{
    namespace fs = std::filesystem;

    using services::RegistryAccess;

    // Counts the log messages written since construction (every vfLog* call appends to the console buffer; errors
    // in every configuration, warnings only while engine logs are enabled).
    class LogWatch
    {
    public:
        LogWatch()
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstNewSequence = util::logSequenceCounter.load();
        }

        size_t count(const std::string& needle) const
        {
            size_t found = 0;
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const auto& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstNewSequence && entry.message.find(needle) != std::string::npos)
                    ++found;
            }
            return found;
        }

    private:
        uint64_t firstNewSequence = 0;
    };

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

    // VK-1828: the frame graph a host registers, read back from its compacted source. Every call must name its tasks
    // with literals and state its access in the call itself; the callers compare the parsed counts with the raw counts
    // of each call, so a form this parser does not understand fails instead of being skipped.
    struct ParsedFramePlan
    {
        std::vector<services::FrameTaskDecl> tasks; // addTask and addRenderHandoff, in source order
        std::vector<std::string> stages;
        std::vector<services::FrameTaskDependency> dependencies;
        size_t taskCalls = 0;
        size_t handoffCalls = 0;
    };

    ParsedFramePlan parseFramePlan(const std::string& code)
    {
        static const std::regex taskCall(R"re(addTask\("([^"]+)",services::RegistryAccess::(None|Shared|Structural),)re");
        static const std::regex handoffCall(R"re(addRenderHandoff\("([^"]+)",)re");
        static const std::regex stageCall(R"re(addExclusiveStage\("([^"]+)",)re");
        static const std::regex dependencyCall(R"re(addDependency\("([^"]+)","([^"]+)"\))re");
        const std::sregex_iterator end;

        ParsedFramePlan plan;
        std::vector<std::pair<std::ptrdiff_t, services::FrameTaskDecl>> placed;
        for (std::sregex_iterator it(code.begin(), code.end(), taskCall); it != end; ++it)
        {
            const std::string access = (*it)[2].str();
            const RegistryAccess value = access == "None" ? RegistryAccess::None
                : access == "Shared" ? RegistryAccess::Shared : RegistryAccess::Structural;
            placed.emplace_back(it->position(0), services::FrameTaskDecl{(*it)[1].str(), value, false});
            ++plan.taskCalls;
        }
        for (std::sregex_iterator it(code.begin(), code.end(), handoffCall); it != end; ++it)
        {
            placed.emplace_back(it->position(0),
                                services::FrameTaskDecl{(*it)[1].str(), RegistryAccess::Structural, true});
            ++plan.handoffCalls;
        }
        std::sort(placed.begin(), placed.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& entry : placed)
            plan.tasks.push_back(std::move(entry.second));

        for (std::sregex_iterator it(code.begin(), code.end(), stageCall); it != end; ++it)
            plan.stages.push_back((*it)[1].str());
        for (std::sregex_iterator it(code.begin(), code.end(), dependencyCall); it != end; ++it)
            plan.dependencies.push_back({(*it)[1].str(), (*it)[2].str()});
        return plan;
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
        graph.addTask("Root", RegistryAccess::None, [&probe, &root]() { observe(probe, root); });
        graph.addTask("Pinned", RegistryAccess::None, [&probe, &pinned]() { observe(probe, pinned); },
                      threading::JobPriority::NORMAL, /*mainThread=*/true);
        graph.addTask("Dependent", RegistryAccess::None, [&probe, &dependent]() { observe(probe, dependent); });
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
        graph.addTask("A", RegistryAccess::None, []() {});
        graph.addTask("B", RegistryAccess::None, []() {}, threading::JobPriority::NORMAL, /*mainThread=*/true);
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
            graph.addTask("Scene", RegistryAccess::None, [&taskRuns]() { ++taskRuns; });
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
            graph.addTask("A", RegistryAccess::None, []() {});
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
        graph.addTask("A", RegistryAccess::None, [&]() { taskTicket.store(ticket.fetch_add(1)); });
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

    TEST_CASE("VK-1822..1824, VK-1924: both hosts register WindowState, WorldSector, AssetLifecycle and RenderTextures "
              "as stages, Render as the handoff, and throw on a refused compile")
    {
        const std::string stages[] = {
            "addExclusiveStage(\"WindowState\",[this](){if(windowStateService)windowStateService->update();});",
            // The trees of the units that a sector brought, before a script's onStart asks for them.
            "addExclusiveStage(\"WorldSector\",[this](){if(worldSectorService)worldSectorService->update();"
            "if(behaviorTreePlayModeHandler)behaviorTreePlayModeHandler->update();});",
            "addExclusiveStage(\"AssetLifecycle\",[this](){if(assetLifecycleService){floatdt=static_cast<float>"
            "(engineTime::Timer::getDeltaTime());assetLifecycleService->update(dt);}});",
            // Last, after everything that destroys entities.
            "assetLifecycleService->update(dt);}});frameTaskGraph->addExclusiveStage(\"RenderTextures\",[this](){"
            "if(renderTexturePlayModeHandler)renderTexturePlayModeHandler->syncWithComponents();});",
        };
        for (const char* file : {"VFEngine/editor/handlers/EditorFrameTaskGraph.cpp",
                                 "VFEngine/runtime/handlers/RuntimeHandler.cpp"})
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            for (const std::string& stage : stages)
            {
                CAPTURE(stage);
                CHECK(countOccurrences(code, stage) == 1);
            }
            for (const char* name : {"WindowState", "WorldSector", "AssetLifecycle", "RenderTextures"})
            {
                CAPTURE(name);
                const std::string quoted = std::string("\"") + name + "\"";
                CHECK(code.find("addTask(" + quoted) == std::string::npos);
                CHECK(code.find("addDependency(" + quoted) == std::string::npos);
                CHECK(code.find("," + quoted + ")") == std::string::npos);
            }

            CHECK(countOccurrences(code, "addRenderHandoff(\"Render\",") == 1);
            CHECK(code.find("addTask(\"Render\"") == std::string::npos);
            CHECK(countOccurrences(code, "if(!frameTaskGraph->compile()){throwstd::logic_error(") == 1);
        }
    }

    TEST_CASE("VK-1931: the world runs on game time in both hosts; the raw delta stays with overlays, asset pacing "
              "and Edit mode")
    {
        const std::string raw = "engineTime::Timer::getDeltaTime()";
        const std::string gameDelta = "static_cast<float>(engineTime::Timer::getGameDeltaTime())";

        const std::string runtime = compactSource("VFEngine/runtime/handlers/RuntimeHandler.cpp");
        CHECK(countOccurrences(runtime, "navmeshService->update(true," + gameDelta + ");") == 1);
        const std::string editor = compactSource("VFEngine/editor/handlers/EditorFrameTaskGraph.cpp");
        CHECK(countOccurrences(editor, "constfloatgameDelta=playing?" + gameDelta + ":0.0f;navmeshService->update("
                                       "playing,gameDelta);") == 1);
        CHECK(countOccurrences(editor, "return" + gameDelta.substr(0, gameDelta.find("engineTime")) +
                                       "playing?engineTime::Timer::getGameDeltaTime():" + raw + ");") == 1);

        for (const std::string* code : {&runtime, &editor})
        {
            CAPTURE(code == &runtime);
            CHECK(countOccurrences(*code, "volumetricNavService->update(realDelta,gameDelta);") == 1);
            for (const char* command : {"weather::UpdateWeatherCommand", "ocean::UpdateOceanCommand",
                                        "atmosphere::UpdateDayNightCommand"})
            {
                CAPTURE(command);
                CHECK(countOccurrences(*code, std::string("events::") + command + "cmd;") == 1);
            }
        }
        for (const char* command : {"weather::UpdateWeatherCommand", "ocean::UpdateOceanCommand"})
        {
            CAPTURE(command);
            const std::string declared = std::string("events::") + command + "cmd;";
            CHECK(countOccurrences(runtime, "floatdt=" + gameDelta + ";" + declared + "cmd.deltaTime=dt;") == 1);
            CHECK(countOccurrences(editor, declared + "cmd.deltaTime=worldDelta(editorModeService&&"
                                                      "editorModeService->isPlayMode());") == 1);
        }
        CHECK(countOccurrences(runtime, "floatdt=" + gameDelta + ";events::atmosphere::UpdateDayNightCommandcmd;") == 1);

        // Runtime: render-texture pacing, AssetLifecycle, EQS, Volumetric. Editor: worldDelta, AssetLifecycle, EQS, the
        // Edit-mode VFX tick, Volumetric. A new reader must say here why it is not on game time.
        CHECK(countOccurrences(runtime, raw) == 4);
        CHECK(countOccurrences(editor, raw) == 5);
    }

    TEST_CASE("the editor applies a script-fatal Stop at the top of the frame callback, before the MCP drain")
    {
        const std::string code = compactSource("VFEngine/editor/handlers/EditorHandler.cpp");
        const std::string apply = "if(playFatalErrorRequested.exchange(false,std::memory_order_relaxed)";
        CHECK(countOccurrences(code, apply) == 1);

        const size_t callback = code.find("bootstrap->setFrameCallback([this](){");
        const size_t applyAt = code.find(apply);
        const size_t drainAt = code.find("mcpHost->drain();");
        const size_t executeAt = code.find("frameTaskGraph->execute();");
        REQUIRE(callback != std::string::npos);
        REQUIRE(applyAt != std::string::npos);
        REQUIRE(drainAt != std::string::npos);
        REQUIRE(executeAt != std::string::npos);
        CHECK(callback < applyAt);
        CHECK(applyAt < drainAt);
        CHECK(drainAt < executeAt);
    }

    TEST_CASE("compile(): a Structural task unordered with a task touching the registry is refused and logged, and "
              "execute() then runs nothing")
    {
        int stageRuns = 0;
        std::atomic<int> taskRuns{0};
        LogWatch watch;

        services::FrameTaskGraph graph;
        graph.addExclusiveStage("Scene", [&stageRuns]() { ++stageRuns; });
        graph.addTask("Spawner", RegistryAccess::Structural, [&taskRuns]() { taskRuns.fetch_add(1); });
        graph.addTask("Reader", RegistryAccess::Shared, [&taskRuns]() { taskRuns.fetch_add(1); });
        CHECK_FALSE(graph.compile());

        CHECK(watch.count("[FrameTaskGraph] 'Spawner' may create or destroy entities but is unordered with "
                          "'Reader'") == 1);
        CHECK(watch.count("[FrameTaskGraph] Refused to compile the frame task graph: 1 error(s) above") == 1);
        CHECK(graph.getTaskNames().empty());

        graph.execute();
        CHECK(stageRuns == 0);
        CHECK(taskRuns.load() == 0);
    }

    TEST_CASE("compile(): two unordered main-thread tasks are refused when one is Structural")
    {
        // enkiTS runs ready pinned tasks first while thread 0 waits, so a pinned task that waits on a parallelFor can
        // start another pinned task in the middle of its own registry iteration: no exemption for thread 0.
        JobScope jobScope;
        services::FrameTaskGraph graph;
        graph.addTask("UI", RegistryAccess::Structural, []() {}, threading::JobPriority::NORMAL, /*mainThread=*/true);
        graph.addTask("Audio", RegistryAccess::Shared, []() {}, threading::JobPriority::NORMAL, /*mainThread=*/true);
        CHECK_FALSE(graph.compile());

        graph.addDependency("Audio", "UI");
        CHECK(graph.compile());
    }

    TEST_CASE("VK-1826: compile() refuses a duplicate task name and an unknown dependency name")
    {
        SUBCASE("duplicate task name")
        {
            LogWatch watch;
            services::FrameTaskGraph graph;
            graph.addTask("A", RegistryAccess::None, []() {});
            graph.addTask("A", RegistryAccess::None, []() {});
            CHECK_FALSE(graph.compile());
            CHECK(watch.count("[FrameTaskGraph] task 'A' is registered twice") == 1);
        }

        SUBCASE("unknown dependency name")
        {
            LogWatch watch;
            services::FrameTaskGraph graph;
            graph.addTask("A", RegistryAccess::None, []() {});
            graph.addDependency("A", "Typo");
            CHECK_FALSE(graph.compile());
            CHECK(watch.count("names 'Typo', which is neither a task nor an exclusive stage") == 1);
        }
    }

    TEST_CASE("compile() wires the checked dependencies: each task runs after the ones it depends on, the render "
              "handoff last")
    {
        JobScope jobScope;

        std::atomic<int> ticket{0};
        std::atomic<int> firstTicket{-1};
        std::atomic<int> secondTicket{-1};
        std::atomic<int> handoffTicket{-1};

        services::FrameTaskGraph graph;
        graph.addRenderHandoff("Render", [&]() { handoffTicket.store(ticket.fetch_add(1)); });
        graph.addTask("Second", RegistryAccess::Shared, [&]() { secondTicket.store(ticket.fetch_add(1)); });
        graph.addTask("First", RegistryAccess::Structural, [&]() { firstTicket.store(ticket.fetch_add(1)); });
        graph.addDependency("Second", "First");
        graph.addDependency("Render", "Second");
        REQUIRE(graph.compile());

        for (int frame = 0; frame < 5; ++frame)
        {
            ticket.store(0);
            graph.execute();
            CHECK(firstTicket.load() == 0);
            CHECK(secondTicket.load() == 1);
            CHECK(handoffTicket.load() == 2);
        }
    }

    TEST_CASE("VK-1828: both hosts run Destruction between Plugins and VFX; the Runtime builds, registers and guards "
              "it, and drops it before its shutdown Play->Edit")
    {
        for (const char* file : {"VFEngine/editor/handlers/EditorFrameTaskGraph.cpp",
                                 "VFEngine/runtime/handlers/RuntimeHandler.cpp"})
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            CHECK(countOccurrences(code, "addTask(\"Destruction\",services::RegistryAccess::Structural,") == 1);
            CHECK(countOccurrences(code, "addDependency(\"Destruction\",\"Plugins\");") == 1);
            CHECK(countOccurrences(code, "addDependency(\"VFX\",\"Destruction\");") == 1);
            CHECK(countOccurrences(code, "addDependency(\"Transforms\",\"Destruction\");") == 1);
        }

        const std::string runtime = compactSource("VFEngine/runtime/handlers/RuntimeHandler.cpp");
        CHECK(countOccurrences(runtime, "destructionService=std::make_shared<services::DestructionServiceImpl>();") == 1);
        CHECK(countOccurrences(runtime, "destructionService->registerEventHandlers();") == 1);
        // Gated on game time like the other gameplay tasks, and guarded: a frame task must never throw.
        CHECK(countOccurrences(runtime,
                  "addTask(\"Destruction\",services::RegistryAccess::Structural,[this](){"
                  "if(engineTime::Timer::isGameTimeActive()&&destructionService){"
                  "floatdt=static_cast<float>(engineTime::Timer::getGameDeltaTime());"
                  "try{destructionService->update(dt);}"
                  "catch(conststd::exception&e){vfLogError(\"[Destruction]updatethrew:{}\",e.what());}}});") == 1);

        // cleanUp: after the subscriptions go, before the Play->Edit publish. The render thread is already stopped
        // there (VK-1839); dropping the service early only skips its ->Edit reset, pointless at shutdown.
        CHECK(countOccurrences(runtime, "destructionService.reset();") == 1);
        const size_t cleanupAt = runtime.find("voidRuntimeHandler::cleanUp(){");
        const size_t unsubscribeAt = runtime.find("cleanupEventSubscriptions();", cleanupAt);
        const size_t resetAt = runtime.find("destructionService.reset();");
        const size_t toEditAt = runtime.find("notification.currentMode=services::EditorMode::Edit;");
        REQUIRE(cleanupAt != std::string::npos);
        REQUIRE(unsubscribeAt != std::string::npos);
        REQUIRE(resetAt != std::string::npos);
        REQUIRE(toEditAt != std::string::npos);
        CHECK(countOccurrences(runtime, "notification.currentMode=services::EditorMode::Edit;") == 1);
        CHECK(cleanupAt < unsubscribeAt);
        CHECK(unsubscribeAt < resetAt);
        CHECK(resetAt < toEditAt);
    }

    TEST_CASE("VK-1828: each host's frame graph, read back from its source, passes checkFrameTaskPlan")
    {
        for (const char* file : {"VFEngine/editor/handlers/EditorFrameTaskGraph.cpp",
                                 "VFEngine/runtime/handlers/RuntimeHandler.cpp"})
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            const ParsedFramePlan plan = parseFramePlan(code);

            // Every registration call was understood (literal names, access stated in the call).
            CHECK(plan.taskCalls == countOccurrences(code, "addTask("));
            CHECK(plan.handoffCalls == countOccurrences(code, "addRenderHandoff("));
            CHECK(plan.stages.size() == countOccurrences(code, "addExclusiveStage("));
            CHECK(plan.dependencies.size() == countOccurrences(code, "addDependency("));
            REQUIRE(plan.taskCalls > 0);
            CHECK(plan.handoffCalls == 1);
            CHECK(plan.stages.size() == 5);

            const auto destruction = std::find_if(plan.tasks.begin(), plan.tasks.end(),
                [](const services::FrameTaskDecl& task) { return task.name == "Destruction"; });
            REQUIRE(destruction != plan.tasks.end());
            CHECK(destruction->access == RegistryAccess::Structural);

            const services::FrameTaskPlanResult result =
                services::checkFrameTaskPlan(plan.tasks, plan.stages, plan.dependencies);
            for (const services::FrameTaskFinding& finding : result.findings)
                FAIL_CHECK(services::describeFinding(finding));
            CHECK(result.ok());
        }
    }
}
