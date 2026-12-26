#pragma once

#include "CoreTools.hpp"

#include "events/threading/TaskGraphEvents.hpp"
#include "stats/GpuPassStats.hpp"
#include "threading/TaskProfiler.hpp"

#include <nlohmann/json.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// VK-1817: the measuring and the JSON of profiler_get (ProfilerTools.cpp). Nothing here dispatches except
// measureFrames, through runOnMain.
namespace mcp::tools::profiling
{
    using FrameSnapshot = ::threading::FrameProfileSnapshot;

    // What only the main thread can answer.
    struct ProfileContext
    {
        events::threading::TaskGraphStructure graph;
        bool vsync = false;
        uint32_t refreshHz = 0;  // 0 = unknown
    };

    struct MeasureTiming
    {
        std::chrono::milliseconds poll{50};
        std::chrono::milliseconds deadline{30000};
    };

    // One reading of render::GpuPassStats.
    struct GpuSample
    {
        bool available = false;  // false: no GPU timestamps, or nothing was rendered (yet, or since the measurement began)
        uint64_t published = 0;  // samples ever published
        float lastMs = 0.0f;
        float emaMs = 0.0f;
        std::vector<float> historyMs;  // oldest first
        ::render::GpuFrameStats passes;
    };

    // The start of the frame's first finished entry (the exclusive "Scene" stage), 0 when none finished. Two of
    // them give the exact time between two frames.
    uint64_t frameStartNs(const FrameSnapshot& frame);

    // The frames that started after `markerNs`; frames without a finished entry are dropped.
    std::vector<FrameSnapshot> framesAfter(std::vector<FrameSnapshot> history, uint64_t markerNs);

    // Records frames until N intervals are complete (N + 1 frames) or the deadline passes, and returns the recorded
    // ones, at most N + 1. Worker thread only. Throws QueueShutdown when the editor exits.
    std::vector<FrameSnapshot> measureFrames(const ToolContext& context, std::size_t frames, MeasureTiming timing = {});

    // For fewer than two recorded frames.
    std::string tooFewFramesError(std::size_t recorded, std::chrono::milliseconds deadline);
    // For a measurement that the deadline cut short.
    std::string partialMeasureNote(std::size_t measured, std::size_t requested, std::chrono::milliseconds deadline);

    // framesMeasured, frame, viewport, tasks, taskCount, truncated and worstFrame. N + 1 frames give N measured ones:
    // the last frame only says when the one before it ended. Needs at least two frames.
    nlohmann::json cpuReport(std::span<const FrameSnapshot> frames, const ProfileContext& context, std::size_t top);

    GpuSample readGpu();

    // Keeps what was published after `publishedBefore` samples. The times stay the last ones while the viewport is not
    // drawn, so without new samples nothing is left: available is false and the pass timings are gone.
    void dropOldGpuFrames(GpuSample& sample, uint64_t publishedBefore);

    // The average covers the newest `frames` GPU frames.
    nlohmann::json gpuReport(const GpuSample& sample, std::size_t frames, bool withPasses, std::size_t top);

    nlohmann::json structureJson(const events::threading::TaskGraphStructure& graph);
}
