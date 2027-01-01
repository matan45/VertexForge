#include <doctest.h>

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/MemoryToolSupport.hpp"
#include "tools/ProfilerToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/asset/AssetDatabaseEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/editor/EditorSettingsEvents.hpp"
#include "events/lifecycle/AssetLifecycleEvents.hpp"
#include "events/memory/CpuMemoryEvents.hpp"
#include "events/project/ApplicationEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/resource/ResourceSchedulerEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/scene/SceneSettingsEvents.hpp"
#include "events/threading/TaskGraphEvents.hpp"

#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <stats/GpuPassStats.hpp>
#include <stats/ProcessMemoryProbe.hpp>
#include <threading/TaskProfiler.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// VK-1817: profiler_get, profiler_set, memory_get, assets_lifecycle_get, memory_set_budget and
// assets_force_release. The reports are pure functions; the tools run against fake engine services.
namespace
{
    namespace profiling = mcp::tools::profiling;
    namespace memtool = mcp::tools::memtool;
    using json = nlohmann::json;
    using threading::FrameProfileSnapshot;
    using threading::TaskProfileEntry;
    using threading::TaskProfiler;

    constexpr uint64_t MB = 1024ull * 1024ull;

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
        DispatcherScope(const DispatcherScope&) = delete;
        DispatcherScope& operator=(const DispatcherScope&) = delete;
    };

    struct ProfilerOff
    {
        ProfilerOff() { TaskProfiler::instance().setEnabled(false); }
        ~ProfilerOff() { TaskProfiler::instance().setEnabled(false); }
        ProfilerOff(const ProfilerOff&) = delete;
        ProfilerOff& operator=(const ProfilerOff&) = delete;
    };

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    double number(const json& value)
    {
        REQUIRE(value.is_number());
        return value.get<double>();
    }

    // ------------------------------------------------------------------
    // Frames
    // ------------------------------------------------------------------

    // Milliseconds after 1 s, so no frame starts at 0.
    uint64_t atMs(double ms)
    {
        return 1'000'000'000ull + static_cast<uint64_t>(ms * 1e6);
    }

    TaskProfileEntry entry(const char* name, uint32_t threadId, double startMs, double durationMs)
    {
        TaskProfileEntry result;
        result.name = name;
        result.threadId = threadId;
        result.startTimeNs = atMs(startMs);
        result.endTimeNs = atMs(startMs + durationMs);
        return result;
    }

    // Frames that start at 0, 16, 32, 80 and 96 ms: intervals of 16, 16, 48 and 16 ms.
    std::vector<FrameProfileSnapshot> fiveFrames()
    {
        std::vector<FrameProfileSnapshot> frames;
        for (const double start : {0.0, 16.0, 32.0, 80.0, 96.0})
        {
            FrameProfileSnapshot frame;
            frame.entries.push_back(entry("Scene", 0, start, 1.0));
            frames.push_back(frame);
        }
        return frames;
    }

    const json* findTask(const json& report, const std::string& name)
    {
        for (const json& task : report["tasks"])
        {
            if (task["name"] == name) return &task;
        }
        return nullptr;
    }

    // ------------------------------------------------------------------
    // The profiler tools against a fake editor loop
    // ------------------------------------------------------------------

    struct ProfilerFixture
    {
        DispatcherScope dispatcherScope;
        ProfilerOff profilerScope;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        ProfilerFixture()
        {
            auto& d = events::EventDispatcher::instance();
            d.registerQueryHandler<events::threading::GetTaskGraphStructureQuery>(
                [](const events::threading::GetTaskGraphStructureQuery&)
                {
                    events::threading::TaskGraphStructure structure;
                    structure.taskNames = {"Input", "ImGuiDraw"};
                    structure.adjacency = {{1}, {}};
                    return structure;
                });
            d.registerQueryHandler<events::threading::IsTaskGraphProfilingEnabledQuery>(
                [](const events::threading::IsTaskGraphProfilingEnabledQuery&)
                {
                    return TaskProfiler::instance().isSwitchedOn();
                });
            d.registerCommandHandler<events::threading::SetTaskGraphProfilingEnabledCommand>(
                [](const events::threading::SetTaskGraphProfilingEnabledCommand& command)
                {
                    TaskProfiler::instance().setEnabled(command.enabled);
                });
            d.registerQueryHandler<events::scene::GetRenderSettingsQuery>(
                [](const events::scene::GetRenderSettingsQuery&) { return types::RenderSettings{}; });
            d.registerQueryHandler<events::application::GetMonitorRefreshRateQuery>(
                [](const events::application::GetMonitorRefreshRateQuery&) -> uint32_t { return 144; });

            mcp::tools::registerProfilerTools(registry, mcp::tools::ToolContext{queue});
        }

        static uint64_t nowNs()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::high_resolution_clock::now().time_since_epoch()).count());
        }

        // One recorded frame of at least 2 ms.
        static void recordFrame()
        {
            TaskProfiler& profiler = TaskProfiler::instance();
            profiler.beginFrame();
            TaskProfileEntry scene;
            scene.name = "Scene";
            scene.startTimeNs = nowNs();
            do
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                scene.endTimeNs = nowNs();
            } while (scene.endTimeNs - scene.startTimeNs < 2'000'000);
            profiler.recordFrame({scene});
        }

        // How many more frames the viewport draws, each of 4 ms GPU time. 0 = minimized.
        int gpuFramesLeft = 1'000'000;

        // The editor's main loop: the drain first, then the frame. The GPU times start with the measurement.
        void runFrame()
        {
            queue.drain(std::chrono::milliseconds(8));
            if (gpuFramesLeft > 0 && TaskProfiler::instance().isEnabled())
            {
                render::GpuPassStats::instance().publishFrameTime(4.0f, 4.0f);
                --gpuFramesLeft;
            }
            recordFrame();
        }

        const mcp::ToolDef& tool(const char* name) const
        {
            const std::shared_ptr<const mcp::ToolDef> found = registry.find(name);
            REQUIRE(found.get() != nullptr);
            return *found;
        }

        std::future<mcp::ToolResult> start(const json& args)
        {
            const mcp::ToolDef& def = tool("profiler_get");
            return std::async(std::launch::async, [&def, args]() { return def.handler(args); });
        }

        mcp::ToolResult measure(const json& args)
        {
            auto future = start(args);
            while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            {
                runFrame();
            }
            return future.get();
        }
    };

    // ------------------------------------------------------------------
    // The memory tools against a fake engine
    // ------------------------------------------------------------------

    resource::AssetEntry loadedAsset(uint64_t guid, resource::AssetType type, uint32_t refs, size_t bytes,
                               float graceRemaining = 0.0f)
    {
        resource::AssetEntry result;
        result.guid = asset::AssetGUID::fromValue(guid);
        result.type = type;
        result.refCount = refs;
        result.state = refs == 0 ? resource::AssetState::PendingRelease : resource::AssetState::Active;
        result.estimatedMemoryBytes = bytes;
        result.graceTimeRemaining = graceRemaining;
        return result;
    }

    struct MemoryFixture
    {
        DispatcherScope dispatcherScope;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        uint64_t cpuBudget = 8192 * MB;
        uint64_t assetBudget = 8192 * MB;
        uint64_t savedBudget = 8192 * MB;
        bool ignoreBudgetCommand = false;
        std::vector<uint64_t> budgetCommands;

        std::vector<resource::AssetEntry> assets;
        std::unordered_map<uint64_t, std::string> paths;  // guid value -> database path
        std::vector<std::string> releaseCommands;
        std::string reacquired;  // a path that is in use again when its release arrives

        bool loadPending = false;
        bool playMode = false;

        MemoryFixture()
        {
            auto& d = events::EventDispatcher::instance();
            d.registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    config::ProjectConfig config;
                    config.projectName = "McpMemory";
                    config.workingDirectory = "C:/p/assets";
                    return config;
                });
            d.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
                [this](const events::scene::IsSceneLoadPendingQuery&) { return loadPending; });
            d.registerQueryHandler<events::editor::IsPlayModeQuery>(
                [this](const events::editor::IsPlayModeQuery&) { return playMode; });

            // 90 MB decoded and 10 MB reserved: 100 MB in use.
            d.registerQueryHandler<events::memory::QueryCpuMemoryStatusQuery>(
                [this](const events::memory::QueryCpuMemoryStatusQuery&)
                {
                    events::memory::CpuMemoryStatus status;
                    status.budgetBytes = cpuBudget;
                    status.trackedBytes = 77 * MB; // staging, not part of the budget
                    status.reservedBytes = 10 * MB;
                    return status;
                });
            d.registerQueryHandler<events::lifecycle::QueryMemoryBudgetQuery>(
                [this](const events::lifecycle::QueryMemoryBudgetQuery&)
                {
                    events::lifecycle::MemoryBudgetStatus status;
                    status.totalBudgetBytes = assetBudget;
                    status.trackedBytes = 90 * MB;
                    return status;
                });
            d.registerCommandHandler<events::memory::SetCpuMemoryBudgetCommand>(
                [this](const events::memory::SetCpuMemoryBudgetCommand& command) -> bool
                {
                    budgetCommands.push_back(command.budgetBytes);
                    if (!ignoreBudgetCommand)
                    {
                        cpuBudget = assetBudget = savedBudget = command.budgetBytes;
                    }
                    return true;
                });
            d.registerQueryHandler<events::editor::GetEditorSettingsQuery>(
                [this](const events::editor::GetEditorSettingsQuery&)
                {
                    config::EditorPreferences preferences;
                    preferences.memory.cpuMemoryBudgetBytes = savedBudget;
                    return preferences;
                });

            d.registerQueryHandler<events::lifecycle::QueryAssetStatsQuery>(
                [this](const events::lifecycle::QueryAssetStatsQuery&) { return assets; });
            d.registerQueryHandler<events::lifecycle::QueryPendingReleasesQuery>(
                [this](const events::lifecycle::QueryPendingReleasesQuery&)
                {
                    std::vector<resource::AssetEntry> pending;
                    for (const auto& e : assets)
                    {
                        if (e.state == resource::AssetState::PendingRelease) pending.push_back(e);
                    }
                    return pending;
                });
            d.registerQueryHandler<events::assetdb::GetAssetPathQuery>(
                [this](const events::assetdb::GetAssetPathQuery& query) -> std::optional<std::string>
                {
                    const auto found = paths.find(query.guid.getValue());
                    return found != paths.end() ? std::optional(found->second) : std::nullopt;
                });
            d.registerCommandHandler<events::lifecycle::ForceReleaseAssetCommand>(
                [this](const events::lifecycle::ForceReleaseAssetCommand& command)
                {
                    releaseCommands.push_back(command.path);
                    for (auto it = assets.begin(); it != assets.end(); ++it)
                    {
                        const auto path = paths.find(it->guid.getValue());
                        if (path == paths.end() || path->second != command.path) continue;
                        if (command.path == reacquired)
                        {
                            it->refCount = 1;
                            it->state = resource::AssetState::Active;
                        }
                        else
                        {
                            assets.erase(it);
                        }
                        return;
                    }
                });

            mcp::tools::registerMemoryTools(registry, mcp::tools::ToolContext{queue});
        }

        void add(const resource::AssetEntry& e, const char* path = nullptr)
        {
            assets.push_back(e);
            if (path != nullptr) paths[e.guid.getValue()] = path;
        }

        mcp::ToolResult call(const char* name, const json& args) const
        {
            const std::shared_ptr<const mcp::ToolDef> found = registry.find(name);
            REQUIRE(found.get() != nullptr);
            return found->handler(args);
        }

        json callOk(const char* name, const json& args) const
        {
            const mcp::ToolResult result = call(name, args);
            INFO(name << " failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        std::string callError(const char* name, const json& args) const
        {
            const mcp::ToolResult result = call(name, args);
            REQUIRE(result.isError);
            return result.text;
        }
    };

    // Every number is different, so a value under the wrong key fails.
    memtool::MemorySample distinctSample()
    {
        memtool::MemorySample sample;
        sample.process = {5000 * MB, 64000 * MB, 40000 * MB};
        sample.assets.trackedBytes = 1100 * MB;
        sample.assets.totalBudgetBytes = 8192 * MB;
        sample.cpu.totalTrackedBytes = 80 * MB;
        sample.cpu.totalReservedBytes = 30 * MB;
        sample.cpu.budgetBytes = 8192 * MB;
        sample.cpu.deferredLoadCount = 3;
        sample.cpu.categories = {{"Import/Mesh", memory::CategoryKind::Transient, 16 * MB, 90 * MB},
                                 {"UploadStaging/Ring", memory::CategoryKind::Staging, 64 * MB, 65 * MB}};
        sample.gpu.allocatedBytes = 3900 * MB;
        sample.gpu.peakBytes = 4100 * MB;
        sample.gpu.allocations = 5120;
        sample.gpu.deviceLocal = {3000 * MB, 3584 * MB, 3100 * MB, 14, 312};
        sample.gpu.hostVisible = {200 * MB, 256 * MB, 210 * MB, 4, 100};
        sample.gpu.dedicatedBytes = 700 * MB;
        sample.gpu.dedicatedDeviceLocalBytes = 640 * MB;
        sample.gpu.dedicatedCount = 9;
        sample.gpu.ringSizeBytes = 63 * MB;
        sample.gpu.ringUsedBytes = 5 * MB;
        sample.gpu.ringPendingTransfers = 6;
        sample.gpu.ringOverflows = 7;
        sample.gpu.vramBudgetBytes = 11000 * MB;
        sample.gpu.vramUsageBytes = 4500 * MB;
        sample.loads = resource::SchedulerStats{21, 22, 23, 24};
        sample.undo = services::UndoHistoryStats{12, 13, 3 * MB + MB / 2, 100, 256 * MB};
        return sample;
    }
}

TEST_SUITE("McpProfilerMemory")
{

// ============================================================
// Profiler reports
// ============================================================

TEST_CASE("VK-1817: frame times come from the starts of consecutive frames")
{
    const auto frames = fiveFrames();
    const json report = profiling::cpuReport(frames, {}, 15);

    // 16, 16, 48, 16 ms
    CHECK(report["framesMeasured"] == 4);
    CHECK(number(report["frame"]["avgMs"]) == doctest::Approx(24.0));
    CHECK(number(report["frame"]["fps"]) == doctest::Approx(41.667));
    CHECK(number(report["frame"]["minMs"]) == doctest::Approx(16.0));
    CHECK(number(report["frame"]["maxMs"]) == doctest::Approx(48.0));
    CHECK(number(report["frame"]["medianMs"]) == doctest::Approx(16.0));
    CHECK(number(report["frame"]["p95Ms"]) == doctest::Approx(48.0));
    CHECK(report["frame"]["hitchCount"] == 1);
    REQUIRE(report["frame"]["hitches"].size() == 1);
    CHECK(report["frame"]["hitches"][0]["frame"] == 2);
    CHECK(number(report["frame"]["hitches"][0]["ms"]) == doctest::Approx(48.0));
    CHECK(number(report["worstFrame"]["ms"]) == doctest::Approx(48.0));

    CHECK_THROWS_AS(profiling::cpuReport(std::span(frames).first(1), {}, 15), std::invalid_argument);
}

TEST_CASE("VK-1817: the viewport time is the status bar's formula")
{
    auto frames = fiveFrames();
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        const double start = static_cast<double>(frames[i].entries[0].startTimeNs - atMs(0.0)) / 1e6;
        frames[i].entries.push_back(entry("ImGuiDraw", 0, start + 2.0, 4.0));
    }

    profiling::ProfileContext context;
    context.refreshHz = 60;
    json viewport = profiling::cpuReport(frames, context, 15)["viewport"];
    // 12, 12, 44, 12 ms
    CHECK(number(viewport["avgMs"]) == doctest::Approx(20.0));
    CHECK(number(viewport["fps"]) == doctest::Approx(50.0));
    CHECK(number(viewport["imguiDrawMs"]) == doctest::Approx(4.0));
    CHECK(viewport["vsync"] == false);
    CHECK(viewport["refreshHz"] == 60);

    context.vsync = true;
    viewport = profiling::cpuReport(frames, context, 15)["viewport"];
    // 16.667, 16.667, 44, 16.667 ms: never faster than the monitor
    CHECK(number(viewport["avgMs"]) == doctest::Approx(23.5));
    CHECK(number(viewport["fps"]) == doctest::Approx(42.553));
    CHECK(viewport["vsync"] == true);

    CHECK(profiling::cpuReport(frames, {}, 15)["viewport"]["refreshHz"].is_null()); // unknown
}

TEST_CASE("VK-1817: task times cover the measured frames only")
{
    auto frames = fiveFrames();
    const double starts[] = {0.0, 16.0, 32.0, 80.0, 96.0};
    const double scriptsMs[] = {2.0, 4.0, 6.0, 8.0, 1000.0}; // the fifth frame only ends the fourth
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        frames[i].entries.push_back(entry("Scripts", 1, starts[i] + 1.0, scriptsMs[i]));
    }
    // Never finished: neither a task nor the start of its frame.
    TaskProfileEntry unfinished = entry("Unfinished", 1, 0.0, 0.0);
    unfinished.startTimeNs = 1;
    unfinished.endTimeNs = 0;
    frames[1].entries.push_back(unfinished);

    const json report = profiling::cpuReport(frames, {}, 15);
    CHECK(number(report["frame"]["avgMs"]) == doctest::Approx(24.0));
    CHECK(findTask(report, "Unfinished") == nullptr);

    const json* scripts = findTask(report, "Scripts");
    REQUIRE(scripts != nullptr);
    CHECK(number((*scripts)["avgUs"]) == doctest::Approx(5000.0));
    CHECK(number((*scripts)["minUs"]) == doctest::Approx(2000.0));
    CHECK(number((*scripts)["maxUs"]) == doctest::Approx(8000.0));
    CHECK(number((*scripts)["percentOfFrame"]) == doctest::Approx(20.833)); // 20 of 96 ms
    CHECK((*scripts)["frames"] == 4);

    // The worst frame is the third one: Scripts 6 ms, Scene 1 ms.
    REQUIRE(report["worstFrame"]["tasks"].size() == 2);
    CHECK(report["worstFrame"]["tasks"][0]["name"] == "Scripts");
    CHECK(number(report["worstFrame"]["tasks"][0]["us"]) == doctest::Approx(6000.0));
    CHECK(report["worstFrame"]["tasks"][1]["name"] == "Scene");
}

TEST_CASE("VK-1817: a task that runs twice in a frame counts once, with its sum")
{
    auto frames = fiveFrames();
    frames[0].entries.push_back(entry("AnimGather", 5, 2.0, 1.0));
    frames[0].entries.push_back(entry("AnimGather", 5, 4.0, 2.0));

    const json report = profiling::cpuReport(frames, {}, 15);
    const json* gather = findTask(report, "AnimGather");
    REQUIRE(gather != nullptr);
    CHECK(number((*gather)["avgUs"]) == doctest::Approx(3000.0));
    CHECK((*gather)["frames"] == 1);
}

TEST_CASE("VK-1817: task kinds, and the top limit")
{
    auto frames = fiveFrames();
    for (FrameProfileSnapshot& frame : frames)
    {
        const double start = static_cast<double>(frame.entries[0].startTimeNs - atMs(0.0)) / 1e6;
        frame.entries.push_back(entry("Scripts", 0, start + 1.0, 5.0)); // the main thread helps with graph tasks
        frame.entries.push_back(entry("SwapchainPresent", 9, start + 6.0, 3.0));
    }
    profiling::ProfileContext context;
    context.graph.taskNames = {"Scripts"};
    context.graph.adjacency = {{}};

    const json report = profiling::cpuReport(frames, context, 15);
    REQUIRE(findTask(report, "Scene") != nullptr);
    CHECK((*findTask(report, "Scene"))["kind"] == "stage");
    CHECK((*findTask(report, "Scripts"))["kind"] == "task");
    CHECK((*findTask(report, "SwapchainPresent"))["kind"] == "other");
    CHECK(report["truncated"] == false);

    const json top = profiling::cpuReport(frames, context, 1);
    REQUIRE(top["tasks"].size() == 1);
    CHECK(top["tasks"][0]["name"] == "Scripts"); // the slowest
    CHECK(top["taskCount"] == 3);
    CHECK(top["truncated"] == true);
}

TEST_CASE("VK-1817: the frame graph as edges")
{
    events::threading::TaskGraphStructure graph;
    graph.taskNames = {"A", "B", "C"};
    graph.adjacency = {{1, 2}, {}, {}};

    const json structure = profiling::structureJson(graph);
    CHECK(structure["tasks"] == json::array({"A", "B", "C"}));
    REQUIRE(structure["edges"].size() == 2);
    CHECK(structure["edges"][0]["before"] == "A");
    CHECK(structure["edges"][0]["after"] == "B");
    CHECK(structure["edges"][1]["before"] == "A");
    CHECK(structure["edges"][1]["after"] == "C");
}

TEST_CASE("VK-1817: framesAfter keeps the frames that started after the marker")
{
    auto frames = fiveFrames();
    frames.push_back({}); // nothing finished in it

    const auto kept = profiling::framesAfter(frames, atMs(20.0));
    REQUIRE(kept.size() == 3);
    CHECK(profiling::frameStartNs(kept[0]) == atMs(32.0));
    CHECK(profiling::frameStartNs(kept[2]) == atMs(96.0));

    CHECK(profiling::framesAfter(frames, atMs(32.0)).size() == 2); // a frame that starts on the marker began before it
    CHECK(profiling::framesAfter(frames, 0).size() == 5);
}

TEST_CASE("VK-1817: the GPU report")
{
    profiling::GpuSample sample;
    json gpu = profiling::gpuReport(sample, 60, false, 15);
    CHECK(gpu["available"] == false);
    CHECK(gpu["lastMs"].is_null());
    CHECK(gpu["avgMs"].is_null());
    CHECK(gpu["emaMs"].is_null());
    CHECK_FALSE(gpu.contains("passes"));

    sample.available = true;
    sample.lastMs = 9.0f;
    sample.emaMs = 7.5f;
    sample.historyMs = {100.0f, 6.0f, 9.0f};
    gpu = profiling::gpuReport(sample, 2, true, 15);
    CHECK(gpu["available"] == true);
    CHECK(number(gpu["lastMs"]) == doctest::Approx(9.0));
    CHECK(number(gpu["avgMs"]) == doctest::Approx(7.5)); // the newest two
    CHECK(gpu["passes"].is_null());                      // no sample yet

    sample.passes.valid = true;
    sample.passes.totalMs = 7.6f;
    sample.passes.barrierCount = 41;
    sample.passes.passTimings = {{"Upscale", 1.0f, 1.1f, false},
                                 {"SceneMeshes", 3.0f, 3.1f, false},
                                 {"VT/SVT Update", 0.4f, 0.5f, true}};
    gpu = profiling::gpuReport(sample, 60, true, 2);
    REQUIRE(gpu["passes"].size() == 2);
    CHECK(gpu["passes"][0]["name"] == "SceneMeshes");
    CHECK(number(gpu["passes"][0]["ms"]) == doctest::Approx(3.0));
    CHECK(number(gpu["passes"][0]["emaMs"]) == doctest::Approx(3.1));
    CHECK(gpu["passes"][0]["nested"] == false);
    CHECK(gpu["passes"][1]["name"] == "Upscale");
    CHECK(gpu["passCount"] == 3);
    CHECK(number(gpu["passesTotalMs"]) == doctest::Approx(7.6));
    CHECK(gpu["barriers"] == 41);
}

TEST_CASE("VK-1817: GPU times from before the measurement are dropped")
{
    profiling::GpuSample sample;
    sample.available = true;
    sample.published = 50;
    sample.lastMs = 9.0f;
    sample.emaMs = 7.5f;
    sample.historyMs = {100.0f, 6.0f, 9.0f};
    sample.passes.valid = true;

    SUBCASE("some are new")
    {
        profiling::dropOldGpuFrames(sample, 48);
        CHECK(sample.historyMs == std::vector<float>{6.0f, 9.0f});
        const json gpu = profiling::gpuReport(sample, 60, false, 15);
        CHECK(number(gpu["avgMs"]) == doctest::Approx(7.5)); // (6 + 9) / 2, although 60 frames were measured
        CHECK(sample.passes.valid);
    }

    SUBCASE("more are new than the history holds")
    {
        profiling::dropOldGpuFrames(sample, 10);
        CHECK(sample.historyMs.size() == 3);
        CHECK(sample.available);
    }

    SUBCASE("none is new")
    {
        profiling::dropOldGpuFrames(sample, 50);
        const json gpu = profiling::gpuReport(sample, 60, true, 15);
        CHECK(gpu["available"] == false);
        CHECK(gpu["lastMs"].is_null());
        CHECK(gpu["avgMs"].is_null());
        CHECK(gpu["emaMs"].is_null());
        CHECK(gpu["passes"].is_null()); // the last timings are as old
    }
}

// ============================================================
// Profiler tools
// ============================================================

TEST_CASE("VK-1817: profiler_get measures the next frames and leaves the switch alone")
{
    ProfilerFixture fixture;

    SUBCASE("switch off")
    {
        const mcp::ToolResult result = fixture.measure({{"frames", 10}, {"structure", true}});
        INFO(result.text);
        REQUIRE_FALSE(result.isError);
        const json& report = result.structured;
        CHECK(report["framesRequested"] == 10);
        CHECK(report["framesMeasured"] == 10);
        CHECK(number(report["frame"]["avgMs"]) >= 2.0);
        CHECK(report["viewport"]["refreshHz"] == 144);
        CHECK(report["tasks"][0]["name"] == "Scene");
        CHECK(report["tasks"][0]["kind"] == "stage");
        CHECK(report["structure"]["edges"].size() == 1);
        CHECK(report["profilingEnabled"] == false);
        CHECK_FALSE(report.contains("note"));

        CHECK_FALSE(TaskProfiler::instance().isEnabled());
        CHECK(TaskProfiler::instance().getHistory().empty());
    }

    SUBCASE("switch on: the history stays")
    {
        TaskProfiler::instance().setEnabled(true);
        const mcp::ToolResult result = fixture.measure({{"frames", 5}});
        REQUIRE_FALSE(result.isError);
        CHECK(result.structured["framesMeasured"] == 5);
        CHECK(result.structured["profilingEnabled"] == true);
        CHECK_FALSE(result.structured.contains("structure"));
        CHECK(TaskProfiler::instance().isSwitchedOn());
        CHECK_FALSE(TaskProfiler::instance().getHistory().empty());
    }

    SUBCASE("two calls at once")
    {
        auto first = fixture.start({{"frames", 5}});
        auto second = fixture.start({{"frames", 20}});
        while (first.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready ||
               second.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        {
            fixture.runFrame();
        }
        CHECK(first.get().structured["framesMeasured"] == 5);
        CHECK(second.get().structured["framesMeasured"] == 20);
        CHECK_FALSE(TaskProfiler::instance().isEnabled());
    }

    SUBCASE("gpuPasses asks for pass timings only during the call")
    {
        auto& gpu = render::GpuPassStats::instance();
        gpu.requestEnabled(false);
        gpu.clear();
        bool requested = false;
        auto future = fixture.start({{"frames", 3}, {"gpuPasses", true}});
        while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        {
            requested = requested || gpu.isEnabledRequested();
            fixture.runFrame();
        }
        const mcp::ToolResult result = future.get();
        CHECK(requested);
        CHECK_FALSE(gpu.isEnabledRequested());
        CHECK(result.structured["gpu"]["available"] == true);
        CHECK(result.structured["gpu"]["passes"].is_null()); // the fake viewport publishes none
        CHECK(contains(result.structured["note"].get<std::string>(), "No GPU pass timings"));
    }

    SUBCASE("a minimized editor has no GPU times, not the last ones")
    {
        auto& gpu = render::GpuPassStats::instance();
        gpu.publishFrameTime(50.0f, 50.0f);
        render::GpuFrameStats passes;
        passes.passTimings = {{"SceneMeshes", 40.0f, 40.0f, false}};
        passes.valid = true;
        gpu.publish(passes);

        fixture.gpuFramesLeft = 0;
        const mcp::ToolResult result = fixture.measure({{"frames", 3}, {"gpuPasses", true}});
        gpu.clear();
        INFO(result.text);
        REQUIRE_FALSE(result.isError);
        CHECK(result.structured["framesMeasured"] == 3);
        const json& report = result.structured["gpu"];
        CHECK(report["available"] == false);
        CHECK(report["lastMs"].is_null());
        CHECK(report["avgMs"].is_null());
        CHECK(report["emaMs"].is_null());
        CHECK(report["passes"].is_null());
        const std::string note = result.structured["note"].get<std::string>();
        CHECK(contains(note, "The viewport drew nothing while measuring"));
        CHECK_FALSE(contains(note, "No GPU pass timings")); // drawing more frames would not help
    }

    SUBCASE("the GPU average leaves out frames from before the call")
    {
        auto& gpu = render::GpuPassStats::instance();
        for (std::size_t i = 0; i < render::GpuPassStats::kHistorySize; ++i)
        {
            gpu.publishFrameTime(100.0f, 100.0f);
        }
        fixture.gpuFramesLeft = 3; // fewer than the measured frames
        const mcp::ToolResult result = fixture.measure({{"frames", 10}});
        REQUIRE_FALSE(result.isError);
        CHECK(result.structured["framesMeasured"] == 10);
        CHECK(result.structured["gpu"]["available"] == true);
        CHECK(number(result.structured["gpu"]["avgMs"]) == doctest::Approx(4.0));
        CHECK(number(result.structured["gpu"]["lastMs"]) == doctest::Approx(4.0));
        CHECK_FALSE(result.structured.contains("note"));
    }
}

TEST_CASE("VK-1817: profiler_get ends when the editor exits")
{
    ProfilerFixture fixture;
    auto future = fixture.start({{"frames", 100}});
    while (!TaskProfiler::instance().isEnabled() &&
           future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
    {
        fixture.queue.drain(std::chrono::milliseconds(8));
    }
    fixture.queue.shutdown();

    REQUIRE((future.wait_for(std::chrono::seconds(5)) == std::future_status::ready));
    CHECK_THROWS_AS(future.get(), mcp::QueueShutdown);
    CHECK_FALSE(TaskProfiler::instance().isEnabled());
}

TEST_CASE("VK-1817: a stalled editor gives what was recorded")
{
    ProfilerFixture fixture;
    const mcp::tools::ToolContext context{fixture.queue};
    const profiling::MeasureTiming timing{std::chrono::milliseconds(10), std::chrono::milliseconds(500)};
    auto future = std::async(std::launch::async,
                             [&context, timing]() { return profiling::measureFrames(context, 10, timing); });
    while (!TaskProfiler::instance().isEnabled() &&
           future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
    {
    }

    SUBCASE("nothing was recorded")
    {
        while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
        {
            fixture.queue.drain(std::chrono::milliseconds(8));
        }
        CHECK(future.get().empty());
    }

    SUBCASE("the main thread is stuck")
    {
        CHECK(future.get().empty()); // no exception: the deadline ends it
    }

    SUBCASE("three frames were recorded")
    {
        // A minute ahead, so they start after the marker of the measurement, whenever that thread sets it
        const uint64_t firstStart = ProfilerFixture::nowNs() + 60'000'000'000ull;
        for (uint64_t i = 0; i < 3; ++i)
        {
            TaskProfileEntry scene;
            scene.name = "Scene";
            scene.startTimeNs = firstStart + i * 16'000'000;
            scene.endTimeNs = scene.startTimeNs + 1'000'000;
            TaskProfiler::instance().recordFrame({scene});
        }
        while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
        {
            fixture.queue.drain(std::chrono::milliseconds(8));
        }
        const auto recorded = future.get();
        REQUIRE(recorded.size() == 3);
        const json report = profiling::cpuReport(recorded, {}, 15);
        CHECK(report["framesMeasured"] == 2);
        CHECK(number(report["frame"]["avgMs"]) == doctest::Approx(16.0));
    }

    CHECK_FALSE(TaskProfiler::instance().isEnabled());
}

TEST_CASE("VK-1817: the messages for too few frames")
{
    CHECK(contains(profiling::tooFewFramesError(0, std::chrono::milliseconds(30000)), "recorded 0 frames in 30 s"));
    CHECK(contains(profiling::tooFewFramesError(1, std::chrono::milliseconds(200)), "recorded 1 frame in 0.2 s"));
    CHECK(profiling::partialMeasureNote(2, 60, std::chrono::milliseconds(30000)) ==
          "only 2 of 60 frames were complete after 30 s.");
}

TEST_CASE("VK-1817: profiler_get checks its arguments")
{
    ProfilerFixture fixture;
    const mcp::ToolHandler& get = fixture.tool("profiler_get").handler;
    CHECK_THROWS_AS(get({{"frames", -1}}), mcp::ArgError);
    CHECK_THROWS_AS(get({{"frames", 101}}), mcp::ArgError);
    CHECK_THROWS_AS(get({{"top", 0}}), mcp::ArgError);
    CHECK_THROWS_AS(get({{"top", 101}}), mcp::ArgError);
    CHECK_THROWS_AS(get({{"seconds", 1}}), mcp::ArgError);

    const mcp::ToolResult off = get({{"frames", 0}});
    CHECK(off.isError);
    CHECK(contains(off.text, "profiler_set {enabled:true}"));
}

TEST_CASE("VK-1817: profiler_set keeps a history that profiler_get reads with frames 0")
{
    ProfilerFixture fixture;
    const mcp::ToolHandler& set = fixture.tool("profiler_set").handler;
    CHECK_THROWS_AS(set(json::object()), mcp::ArgError);
    CHECK_THROWS_AS(set({{"enabled", 1}}), mcp::ArgError);
    CHECK_THROWS_AS(set({{"enabled", true}, {"frames", 5}}), mcp::ArgError);

    json reply = set({{"enabled", true}}).structured;
    CHECK(reply["enabled"] == true);
    CHECK(reply["previous"] == false);
    CHECK(reply["recordedFrames"] == 0);

    const auto readHistory = [&fixture]()
    {
        auto future = fixture.start({{"frames", 0}});
        while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
        {
            fixture.queue.drain(std::chrono::milliseconds(8)); // no new frame
        }
        return future.get();
    };
    const mcp::ToolResult tooEarly = readHistory();
    CHECK(tooEarly.isError);
    CHECK(contains(tooEarly.text, "fewer than 2 frames"));

    for (const FrameProfileSnapshot& frame : fiveFrames())
    {
        TaskProfiler::instance().recordFrame(frame.entries);
    }
    const mcp::ToolResult history = readHistory();
    INFO(history.text);
    REQUIRE_FALSE(history.isError);
    CHECK(history.structured["framesRequested"] == 0);
    CHECK(history.structured["framesMeasured"] == 4);
    CHECK(number(history.structured["frame"]["maxMs"]) == doctest::Approx(48.0));
    CHECK(history.structured["profilingEnabled"] == true);
    CHECK_FALSE(history.structured.contains("note"));

    reply = set({{"enabled", false}}).structured;
    CHECK(reply["enabled"] == false);
    CHECK(reply["previous"] == true);
    CHECK(reply["recordedFrames"] == 0); // switching off clears the history
}

// ============================================================
// Memory reports
// ============================================================

TEST_CASE("VK-1817: every memory number is reported under its own key")
{
    memtool::MemorySample sample = distinctSample();
    const json report = memtool::memoryJson(sample);

    CHECK(number(report["process"]["workingSetMB"]) == doctest::Approx(5000.0));
    CHECK(number(report["process"]["trackedMB"]) == doctest::Approx(1180.0));   // 1100 + 80
    CHECK(number(report["process"]["untrackedMB"]) == doctest::Approx(3820.0)); // 5000 - 1180
    CHECK(number(report["process"]["systemTotalMB"]) == doctest::Approx(64000.0));
    CHECK(number(report["process"]["systemAvailableMB"]) == doctest::Approx(40000.0));

    CHECK(report["cpu"]["budgetMB"] == 8192);
    CHECK(number(report["cpu"]["usedMB"]) == doctest::Approx(1130.0));     // 1100 + 30
    CHECK(number(report["cpu"]["headroomMB"]) == doctest::Approx(7062.0)); // 8192 - 1130
    CHECK(number(report["cpu"]["decodedAssetsMB"]) == doctest::Approx(1100.0));
    CHECK(number(report["cpu"]["reservedMB"]) == doctest::Approx(30.0));
    CHECK(number(report["cpu"]["transientMB"]) == doctest::Approx(80.0));
    CHECK(report["cpu"]["gate"] == "Open");
    CHECK(report["cpu"]["deferredLoads"] == 3);
    REQUIRE(report["cpu"]["categories"].size() == 2);
    CHECK(report["cpu"]["categories"][0]["name"] == "UploadStaging/Ring"); // largest first
    CHECK(report["cpu"]["categories"][0]["kind"] == "Staging");
    CHECK(number(report["cpu"]["categories"][0]["MB"]) == doctest::Approx(64.0));
    CHECK(number(report["cpu"]["categories"][0]["peakMB"]) == doctest::Approx(65.0));
    CHECK(report["cpu"]["categories"][1]["name"] == "Import/Mesh");

    CHECK(report["assets"]["budgetMB"] == 8192);
    CHECK(number(report["assets"]["trackedMB"]) == doctest::Approx(1100.0));
    CHECK(report["assets"]["overBudget"] == false);

    const json& gpu = report["gpu"];
    CHECK(number(gpu["allocatedMB"]) == doctest::Approx(3900.0));
    CHECK(number(gpu["peakMB"]) == doctest::Approx(4100.0));
    CHECK(gpu["allocations"] == 5120);
    CHECK(number(gpu["deviceLocal"]["usedMB"]) == doctest::Approx(3000.0));
    CHECK(number(gpu["deviceLocal"]["capacityMB"]) == doctest::Approx(3584.0));
    CHECK(number(gpu["deviceLocal"]["peakMB"]) == doctest::Approx(3100.0));
    CHECK(gpu["deviceLocal"]["blocks"] == 14);
    CHECK(number(gpu["deviceLocal"]["fragmentationPercent"]) == doctest::Approx(3.12));
    CHECK(number(gpu["hostVisible"]["usedMB"]) == doctest::Approx(200.0));
    CHECK(number(gpu["hostVisible"]["fragmentationPercent"]) == doctest::Approx(1.0));
    CHECK(number(gpu["dedicated"]["MB"]) == doctest::Approx(700.0));
    CHECK(number(gpu["dedicated"]["deviceLocalMB"]) == doctest::Approx(640.0));
    CHECK(gpu["dedicated"]["count"] == 9);
    CHECK(number(gpu["stagingRing"]["sizeMB"]) == doctest::Approx(63.0));
    CHECK(number(gpu["stagingRing"]["usedMB"]) == doctest::Approx(5.0));
    CHECK(gpu["stagingRing"]["pendingTransfers"] == 6);
    CHECK(gpu["stagingRing"]["overflows"] == 7);
    CHECK(number(gpu["vram"]["budgetMB"]) == doctest::Approx(11000.0));
    CHECK(number(gpu["vram"]["usageMB"]) == doctest::Approx(4500.0));

    CHECK(report["loads"]["pending"] == 21);
    CHECK(report["loads"]["inFlight"] == 22);
    CHECK(report["loads"]["completedLastFrame"] == 23);
    CHECK(report["loads"]["cancelledLastFrame"] == 24);
    CHECK(report["undo"]["undoSteps"] == 12);
    CHECK(report["undo"]["redoSteps"] == 13);
    CHECK(number(report["undo"]["MB"]) == doctest::Approx(3.5));
    CHECK(report["undo"]["maxSteps"] == 100);
    CHECK(number(report["undo"]["maxMB"]) == doctest::Approx(256.0));
    CHECK(report["warnings"].empty());

    sample.gpu.vramBudgetBytes = 0; // the driver was not asked yet
    sample.loads.reset();
    sample.undo.reset();
    const json other = memtool::memoryJson(sample);
    CHECK(other["gpu"]["vram"].is_null());
    CHECK(other["loads"].is_null());
    CHECK(other["undo"].is_null());
}

TEST_CASE("VK-1817: memory warnings")
{
    memtool::MemorySample sample = distinctSample();

    SUBCASE("no budget: no headroom and nothing to warn about")
    {
        sample.cpu.budgetBytes = 0;
        sample.assets.totalBudgetBytes = 0;
        const json report = memtool::memoryJson(sample);
        CHECK(report["cpu"]["budgetMB"] == 0);
        CHECK(report["cpu"]["headroomMB"].is_null());
        CHECK(report["warnings"].empty());
    }

    SUBCASE("two different budgets")
    {
        sample.assets.totalBudgetBytes = 4096 * MB;
        const json report = memtool::memoryJson(sample);
        REQUIRE(report["warnings"].size() == 1);
        CHECK(contains(report["warnings"][0].get<std::string>(), "The asset budget (4096 MB) differs"));
    }

    SUBCASE("over both budgets")
    {
        sample.cpu.budgetBytes = 1000 * MB;
        sample.assets.totalBudgetBytes = 1000 * MB;
        sample.assets.overBudget = true;
        const json report = memtool::memoryJson(sample);
        CHECK(number(report["cpu"]["headroomMB"]) == doctest::Approx(0.0)); // never negative or wrapped
        REQUIRE(report["warnings"].size() == 2);
        CHECK(contains(report["warnings"][0].get<std::string>(), "Over the CPU budget: 1130 MB in use, budget 1000 MB"));
        CHECK(contains(report["warnings"][1].get<std::string>(),
                       "Over the asset budget: 1100 MB of assets loaded, budget 1000 MB"));
    }

    SUBCASE("over the CPU budget only")
    {
        sample.cpu.budgetBytes = 1120 * MB;           // 1100 decoded + 30 reserved is more,
        sample.assets.totalBudgetBytes = 1120 * MB;   // the assets alone are not
        const json report = memtool::memoryJson(sample);
        REQUIRE(report["warnings"].size() == 1);
        CHECK(contains(report["warnings"][0].get<std::string>(), "Over the CPU budget: 1130 MB in use, budget 1120 MB"));
    }

    SUBCASE("over the asset budget only")
    {
        sample.cpu.budgetBytes = 0; // no CPU budget, so naming it would say "budget 0 MB"
        sample.assets.totalBudgetBytes = 1000 * MB;
        sample.assets.overBudget = true;
        const json report = memtool::memoryJson(sample);
        REQUIRE(report["warnings"].size() == 2);
        CHECK(contains(report["warnings"][0].get<std::string>(),
                       "Over the asset budget: 1100 MB of assets loaded, budget 1000 MB"));
        CHECK(contains(report["warnings"][1].get<std::string>(), "The asset budget (1000 MB) differs"));
    }

    SUBCASE("closed gate")
    {
        sample.cpu.gateState = memory::GateState::Closed;
        const json report = memtool::memoryJson(sample);
        CHECK(report["cpu"]["gate"] == "Closed");
        REQUIRE(report["warnings"].size() == 1);
        CHECK(contains(report["warnings"][0].get<std::string>(), "gate is Closed; loads waiting for memory: 3"));
    }
}

TEST_CASE("VK-1817: loaded assets are filtered, sorted and cut")
{
    const std::vector<resource::AssetEntry> entries{
        loadedAsset(1, resource::AssetType::Mesh, 4, 12 * MB + MB / 2),
        loadedAsset(2, resource::AssetType::Texture, 1, 800 * MB),
        loadedAsset(3, resource::AssetType::Texture, 0, 21 * MB, 3.2f),
        loadedAsset(4, resource::AssetType::Audio, 0, 2 * MB, 1.5f),
        loadedAsset(5, resource::AssetType::Material, 2, 0)};
    const memtool::AssetPaths paths{
        {entries[0].guid, "models/tank.vfMesh"},
        {entries[1].guid, "textures/sky.vfImage"},
        {entries[2].guid, "textures/old.vfImage"},
        {entries[4].guid, "materials/steel.vfMat"}}; // the audio clip is unknown to the asset database

    memtool::LifecycleFilter filter;
    filter.max = 2;
    json report = memtool::lifecycleJson(entries, paths, filter);
    CHECK(report["totals"]["assets"] == 5);
    CHECK(report["totals"]["pendingRelease"] == 2);
    CHECK(number(report["totals"]["MB"]) == doctest::Approx(835.5));
    REQUIRE(report["byType"].size() == 4);
    CHECK(report["byType"][0]["type"] == "Texture");
    CHECK(report["byType"][0]["count"] == 2);
    CHECK(number(report["byType"][0]["MB"]) == doctest::Approx(821.0));
    CHECK(report["matched"] == 5);
    CHECK(report["truncated"] == true);
    REQUIRE(report["assets"].size() == 2);
    CHECK(report["assets"][0]["path"] == "textures/sky.vfImage");
    CHECK(report["assets"][0]["guid"] == "0000000000000002");
    CHECK(report["assets"][0]["type"] == "Texture");
    CHECK(report["assets"][0]["refs"] == 1);
    CHECK(report["assets"][0]["state"] == "active");
    CHECK_FALSE(report["assets"][0].contains("graceSeconds"));
    CHECK(report["assets"][1]["path"] == "textures/old.vfImage");
    CHECK(report["assets"][1]["state"] == "pendingRelease");
    CHECK(number(report["assets"][1]["graceSeconds"]) == doctest::Approx(3.2));

    const auto pathsOf = [&entries, &paths](const memtool::LifecycleFilter& wanted)
    {
        std::vector<std::string> listed;
        const json reply = memtool::lifecycleJson(entries, paths, wanted); // named: a range-for would not keep it alive
        for (const json& item : reply["assets"])
        {
            listed.push_back(item["path"].is_null() ? "(null)" : item["path"].get<std::string>());
        }
        return listed;
    };
    const std::vector<std::string> byRefs{"models/tank.vfMesh", "materials/steel.vfMat", "textures/sky.vfImage",
                                          "textures/old.vfImage", "(null)"};
    const std::vector<std::string> byPath{"materials/steel.vfMat", "models/tank.vfMesh", "textures/old.vfImage",
                                          "textures/sky.vfImage", "(null)"};
    const std::vector<std::string> pendingOnly{"textures/old.vfImage", "(null)"};
    const std::vector<std::string> tankOnly{"models/tank.vfMesh"};
    const std::vector<std::string> texturesOnly{"textures/sky.vfImage", "textures/old.vfImage"};

    filter = {};
    filter.sortBy = memtool::SortBy::Refs;
    CHECK(pathsOf(filter) == byRefs);
    filter.sortBy = memtool::SortBy::Path;
    CHECK(pathsOf(filter) == byPath);
    filter = {};
    filter.state = resource::AssetState::PendingRelease;
    CHECK(pathsOf(filter) == pendingOnly);
    filter = {};
    filter.contains = "TANK";
    CHECK(pathsOf(filter) == tankOnly);
    filter = {};
    filter.type = resource::AssetType::Texture;
    CHECK(pathsOf(filter) == texturesOnly);
}

TEST_CASE("VK-1817: asset paths are made relative without touching the disk")
{
    const std::filesystem::path root("C:/p/assets");
    CHECK(memtool::relativeToRoot(root, "c:/P/Assets/models/a.vfMesh") == "models/a.vfMesh");
    CHECK(memtool::relativeToRoot(root, "C:/p/assets2/x") == "C:/p/assets2/x");
    CHECK(memtool::relativeToRoot(std::nullopt, "C:/p/assets/x") == "C:/p/assets/x");
}

TEST_CASE("VK-1817: only assets that lost their last reference a while ago are released")
{
    std::vector<resource::AssetEntry> pending{
        loadedAsset(1, resource::AssetType::Texture, 0, MB, 4.9f),   // 0.1 s ago
        loadedAsset(2, resource::AssetType::Texture, 0, MB, 4.5f),   // 0.5 s ago
        loadedAsset(3, resource::AssetType::Texture, 1, MB),         // referenced
        loadedAsset(4, resource::AssetType::Texture, 0, MB, 0.0f)};
    const memtool::ReleaseSelection selection = memtool::selectReleasable(pending, 5.0f, 1);
    REQUIRE(selection.tooRecent.size() == 1);
    CHECK(selection.tooRecent[0].guid.getValue() == 1);
    REQUIRE(selection.release.size() == 1); // the limit
    CHECK(selection.release[0].guid.getValue() == 2);
}

// ============================================================
// Memory tools
// ============================================================

TEST_CASE("VK-1817: memory_set_budget")
{
    MemoryFixture fixture;

    CHECK_THROWS_AS(fixture.call("memory_set_budget", json::object()), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("memory_set_budget", {{"budgetMB", -1}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("memory_set_budget", {{"budgetMB", 65537}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("memory_set_budget", {{"budgetMB", 4096}, {"save", false}}), mcp::ArgError);

    // 100 MB are in use.
    const std::string tooSmall = fixture.callError("memory_set_budget", {{"budgetMB", 99}});
    CHECK(contains(tooSmall, "budgetMB 99 is below the 100 MB in use"));
    CHECK(contains(tooSmall, "Use at least 100, or 0 for no budget"));
    CHECK(fixture.budgetCommands.empty());

    json reply = fixture.callOk("memory_set_budget", {{"budgetMB", 4096}});
    REQUIRE(fixture.budgetCommands.size() == 1);
    CHECK(fixture.budgetCommands[0] == 4294967296ull);
    CHECK(reply["budgetMB"] == 4096);
    CHECK(reply["previousBudgetMB"] == 8192);
    CHECK(number(reply["usedMB"]) == doctest::Approx(100.0));
    CHECK(reply["changed"] == true);
    CHECK(reply["saved"] == true);

    reply = fixture.callOk("memory_set_budget", {{"budgetMB", 4096}});
    CHECK(reply["changed"] == false);
    CHECK(reply["previousBudgetMB"] == 4096);
    CHECK(fixture.budgetCommands.size() == 1);

    // One budget alone is out of step: set again.
    fixture.assetBudget = 2048 * MB;
    CHECK(fixture.callOk("memory_set_budget", {{"budgetMB", 4096}})["changed"] == true);
    CHECK(fixture.budgetCommands.size() == 2);

    fixture.playMode = true; // allowed there
    reply = fixture.callOk("memory_set_budget", {{"budgetMB", 0}});
    CHECK(fixture.budgetCommands.back() == 0);
    CHECK(reply["budgetMB"] == 0);

    fixture.loadPending = true;
    CHECK(contains(fixture.callError("memory_set_budget", {{"budgetMB", 4096}}), "scene load is in progress"));
    fixture.loadPending = false;
    CHECK(fixture.budgetCommands.size() == 3);

    fixture.ignoreBudgetCommand = true;
    CHECK(contains(fixture.callError("memory_set_budget", {{"budgetMB", 4096}}), "did not take the budget over"));
}

TEST_CASE("VK-1817: assets_lifecycle_get reports paths relative to the MCP root")
{
    MemoryFixture fixture;
    fixture.add(loadedAsset(1, resource::AssetType::Mesh, 4, 12 * MB), "C:/p/assets/models/tank.vfMesh");
    fixture.add(loadedAsset(2, resource::AssetType::Audio, 0, 2 * MB, 3.0f));

    const json report = fixture.callOk("assets_lifecycle_get", json::object());
    REQUIRE(report["assets"].size() == 2);
    CHECK(report["assets"][0]["path"] == "models/tank.vfMesh");
    CHECK(report["assets"][1]["path"].is_null());

    CHECK(fixture.callOk("assets_lifecycle_get", {{"type", "audio"}})["matched"] == 1);
    CHECK(fixture.callOk("assets_lifecycle_get", {{"state", "active"}})["matched"] == 1);
    CHECK(fixture.callOk("assets_lifecycle_get", {{"contains", "Tank"}})["matched"] == 1);
    CHECK_THROWS_AS(fixture.call("assets_lifecycle_get", {{"type", "Car"}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_lifecycle_get", {{"max", 0}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_lifecycle_get", {{"limit", 5}}), mcp::ArgError);
}

TEST_CASE("VK-1817: assets_force_release checks its arguments and the scene")
{
    MemoryFixture fixture;
    fixture.add(loadedAsset(1, resource::AssetType::Texture, 0, MB, 1.0f), "C:/p/assets/a.vfImage");

    CHECK_THROWS_AS(fixture.call("assets_force_release", json::object()), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_force_release", {{"path", "a.vfImage"}, {"allPending", true}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_force_release", {{"allPending", false}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_force_release", {{"path", ""}}), mcp::ArgError);
    CHECK_THROWS_AS(fixture.call("assets_force_release", {{"force", true}}), mcp::ArgError);

    fixture.loadPending = true;
    CHECK(contains(fixture.callError("assets_force_release", {{"allPending", true}}), "scene load is in progress"));
    CHECK(fixture.releaseCommands.empty());
}

TEST_CASE("VK-1817: assets_force_release releases at most 64 pending assets")
{
    MemoryFixture fixture;
    for (uint64_t i = 1; i <= 70; ++i)
    {
        fixture.add(loadedAsset(i, resource::AssetType::Texture, 0, MB, 1.0f),
                    ("C:/p/assets/t" + std::to_string(i) + ".vfImage").c_str());
    }
    fixture.add(loadedAsset(100, resource::AssetType::Mesh, 2, 5 * MB), "C:/p/assets/used.vfMesh");

    const json report = fixture.callOk("assets_force_release", {{"allPending", true}});
    CHECK(report["released"].size() == 64);
    CHECK(report["released"][0]["path"] == "t1.vfImage");
    CHECK(report["released"][0]["type"] == "Texture");
    CHECK(number(report["released"][0]["MB"]) == doctest::Approx(1.0));
    CHECK(number(report["releasedMB"]) == doctest::Approx(64.0));
    CHECK(report["skipped"].empty());
    CHECK(report["pendingRelease"] == 6);
    CHECK(number(report["trackedMB"]) == doctest::Approx(11.0)); // 6 x 1 + 5
    CHECK(fixture.releaseCommands.size() == 64);
    CHECK(fixture.releaseCommands[0] == "C:/p/assets/t1.vfImage"); // the database's own path
}

TEST_CASE("VK-1817: assets_force_release says why it skipped an asset")
{
    MemoryFixture fixture;
    fixture.add(loadedAsset(1, resource::AssetType::Texture, 0, MB, 4.9f), "C:/p/assets/recent.vfImage");
    fixture.add(loadedAsset(2, resource::AssetType::Audio, 0, MB, 1.0f)); // no path
    fixture.add(loadedAsset(3, resource::AssetType::Mesh, 0, MB, 1.0f), "C:/p/assets/back.vfMesh");
    fixture.reacquired = "C:/p/assets/back.vfMesh";

    const json report = fixture.callOk("assets_force_release", {{"allPending", true}});
    CHECK(report["released"].empty());
    REQUIRE(report["skipped"].size() == 3);
    CHECK(report["skipped"][0]["path"] == "recent.vfImage");
    CHECK(contains(report["skipped"][0]["reason"].get<std::string>(), "released a moment ago"));
    CHECK(report["skipped"][1]["path"].is_null());
    CHECK(report["skipped"][1]["guid"] == "0000000000000002");
    CHECK(report["skipped"][1]["reason"] == "no path in the asset database");
    CHECK(report["skipped"][2]["reason"] == "referenced again");
    CHECK(report["pendingRelease"] == 2);
}

TEST_CASE("VK-1817: assets_force_release of one asset")
{
    MemoryFixture fixture;
    fixture.add(loadedAsset(1, resource::AssetType::Mesh, 2, MB), "C:/p/assets/models/tank.vfMesh");
    fixture.add(loadedAsset(2, resource::AssetType::Texture, 0, MB, 1.0f), "C:/p/assets/textures/old.vfImage");
    fixture.add(loadedAsset(0xab, resource::AssetType::Texture, 0, MB, 1.0f), "C:/p/assets/textures/older.vfImage");

    CHECK(contains(fixture.callError("assets_force_release", {{"path", "models/tank.vfMesh"}}),
                   "'models/tank.vfMesh' is in use (2 references)"));
    CHECK(fixture.releaseCommands.empty());

    json report = fixture.callOk("assets_force_release", {{"path", "models/none.vfMesh"}});
    CHECK(report["released"].empty());
    CHECK(report["note"] == "'models/none.vfMesh' is not loaded");

    report = fixture.callOk("assets_force_release", {{"path", "Textures/OLD.vfImage"}}); // as the file system compares
    REQUIRE(report["released"].size() == 1);
    CHECK(report["released"][0]["path"] == "textures/old.vfImage");
    CHECK(report["pendingRelease"] == 1);

    report = fixture.callOk("assets_force_release", {{"path", "00000000000000ab"}});
    REQUIRE(report["released"].size() == 1);
    CHECK(report["released"][0]["path"] == "textures/older.vfImage");
    CHECK_FALSE(report.contains("note"));
}

// ============================================================
// Registration and the engine side
// ============================================================

TEST_CASE("VK-1817: the six tools are registered as designed")
{
    const DispatcherScope scope; // no handlers: registering must not dispatch
    mcp::MainThreadQueue queue;
    mcp::ToolRegistry registry;
    mcp::tools::registerProfilerTools(registry, mcp::tools::ToolContext{queue});
    mcp::tools::registerMemoryTools(registry, mcp::tools::ToolContext{queue});
    CHECK(registry.size() == 6);

    const std::set<std::string> readers{"profiler_get", "memory_get", "assets_lifecycle_get"};
    for (const char* name : {"profiler_get", "profiler_set", "memory_get", "assets_lifecycle_get", "memory_set_budget",
                             "assets_force_release"})
    {
        CAPTURE(name);
        const std::shared_ptr<const mcp::ToolDef> def = registry.find(name);
        REQUIRE(def.get() != nullptr);
        CHECK_FALSE(def->title.empty());
        CHECK(def->readOnly == readers.contains(name));
        CHECK(def->destructive == (std::string(name) == "assets_force_release"));
        CHECK((def->affinity == mcp::ThreadAffinity::Worker) == (std::string(name) == "profiler_get"));
        CHECK(def->inputSchema["additionalProperties"] == false);
    }
}

TEST_CASE("VK-1817: the process memory probe answers")
{
    const memory::ProcessMemoryInfo info = memory::queryProcessMemory();
    CHECK(info.workingSetBytes > 0);
    CHECK(info.systemTotalBytes > info.workingSetBytes);
}

TEST_CASE("VK-1817: the lifecycle service answers the load queue query")
{
    const DispatcherScope scope;
    services::AssetLifecycleServiceImpl service;
    service.registerEventHandlers();
    CHECK_NOTHROW(events::EventDispatcher::instance().query(events::resource::GetResourceSchedulerStatsQuery{}));
}

}
