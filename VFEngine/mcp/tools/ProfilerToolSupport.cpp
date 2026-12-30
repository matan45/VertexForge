#include "ProfilerToolSupport.hpp"

#include "stats/FrameHistoryMath.hpp"
#include "stats/ViewportFrameTime.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>

namespace mcp::tools::profiling
{
    namespace
    {
        constexpr double nsPerMs = 1e6;
        constexpr double nsPerUs = 1e3;
        constexpr std::size_t maxHitches = 10;
        constexpr std::size_t worstFrameTasks = 5;
        constexpr double percentile95 = 0.95;

        double round3(double value)
        {
            return std::round(value * 1000.0) / 1000.0;
        }

        nlohmann::json fpsJson(double ms)
        {
            return ms > 0.0 ? nlohmann::json(round3(1000.0 / ms)) : nlohmann::json(nullptr);
        }

        double average(const std::vector<double>& values)
        {
            return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
        }

        std::string secondsText(std::chrono::milliseconds duration)
        {
            return std::format("{:g} s", std::chrono::duration<double>(duration).count());
        }

        uint64_t nowNs()
        {
            // The clock of TaskProfileEntry.
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::high_resolution_clock::now().time_since_epoch()).count());
        }

        struct TaskTime
        {
            std::string name;
            uint32_t threadId = 0;
            double ns = 0.0;
        };

        // One item per task name: a name that was recorded twice in a frame counts with its sum.
        std::vector<TaskTime> taskTimes(const FrameSnapshot& frame)
        {
            std::vector<TaskTime> times;
            for (const ::threading::TaskProfileEntry& entry : frame.entries)
            {
                if (entry.endTimeNs == 0 || entry.endTimeNs < entry.startTimeNs)
                {
                    continue;
                }
                const double ns = static_cast<double>(entry.endTimeNs - entry.startTimeNs);
                const auto known = std::find_if(times.begin(), times.end(),
                                                [&entry](const TaskTime& time) { return time.name == entry.name; });
                if (known != times.end())
                {
                    known->ns += ns;
                }
                else
                {
                    times.push_back({entry.name, entry.threadId, ns});
                }
            }
            return times;
        }

        struct TaskTotals
        {
            uint32_t threadId = 0;
            double totalNs = 0.0;
            double minNs = std::numeric_limits<double>::max();
            double maxNs = 0.0;
            std::size_t frames = 0;
        };

        nlohmann::json worstFrameJson(const FrameSnapshot& frame, double ms)
        {
            std::vector<TaskTime> times = taskTimes(frame);
            std::sort(times.begin(), times.end(), [](const TaskTime& a, const TaskTime& b)
            {
                return a.ns != b.ns ? a.ns > b.ns : a.name < b.name;
            });
            times.resize(std::min(times.size(), worstFrameTasks));

            nlohmann::json tasks = nlohmann::json::array();
            for (const TaskTime& time : times)
            {
                tasks.push_back({{"name", time.name}, {"us", round3(time.ns / nsPerUs)}});
            }
            return {{"ms", round3(ms)}, {"tasks", std::move(tasks)}};
        }
    }

    uint64_t frameStartNs(const FrameSnapshot& frame)
    {
        uint64_t start = 0;
        for (const ::threading::TaskProfileEntry& entry : frame.entries)
        {
            if (entry.endTimeNs > 0 && (start == 0 || entry.startTimeNs < start))
            {
                start = entry.startTimeNs;
            }
        }
        return start;
    }

    std::vector<FrameSnapshot> framesAfter(std::vector<FrameSnapshot> history, uint64_t markerNs)
    {
        std::erase_if(history, [markerNs](const FrameSnapshot& frame) { return frameStartNs(frame) <= markerNs; });
        return history;
    }

    std::vector<FrameSnapshot> measureFrames(const ToolContext& context, std::size_t frames, MeasureTiming timing)
    {
        const ::threading::TaskProfilerCapture capture;
        const uint64_t markerNs = nowNs();
        const auto deadline = std::chrono::steady_clock::now() + timing.deadline;
        const std::size_t needed = frames + 1;

        while (true)
        {
            std::this_thread::sleep_for(timing.poll);
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() > 0)
            {
                try
                {
                    // Nothing to run there: it only ends the measurement when the editor exits. The history is copied
                    // on this thread, since a copy on the main thread would count as frame time.
                    context.runOnMain([]() -> nlohmann::json { return nullptr; }, left);
                }
                catch (const MainThreadTimeout&)
                {
                    // The main thread is stuck: report the frames that were recorded before.
                }
            }

            std::vector<FrameSnapshot> recorded =
                framesAfter(::threading::TaskProfiler::instance().getHistoryChronological(), markerNs);
            if (recorded.size() >= needed)
            {
                recorded.resize(needed);
                return recorded;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return recorded;
            }
        }
    }

    std::string tooFewFramesError(std::size_t recorded, std::chrono::milliseconds deadline)
    {
        return "the editor recorded " + std::to_string(recorded) + (recorded == 1 ? " frame in " : " frames in ") +
               secondsText(deadline) + " (a modal dialog or a long load blocks its main thread); try again when it responds";
    }

    std::string partialMeasureNote(std::size_t measured, std::size_t requested, std::chrono::milliseconds deadline)
    {
        return "only " + std::to_string(measured) + " of " + std::to_string(requested) + " frames were complete after " +
               secondsText(deadline) + ".";
    }

    nlohmann::json cpuReport(std::span<const FrameSnapshot> frames, const ProfileContext& context, std::size_t top)
    {
        if (frames.size() < 2)
        {
            throw std::invalid_argument("a profile needs at least two recorded frames");
        }
        const std::size_t count = frames.size() - 1;

        std::vector<double> frameMs(count);
        std::vector<float> plotMs(count);  // FrameHistoryMath takes floats
        std::vector<double> viewportMs(count);
        std::vector<double> imguiMs(count);
        std::map<std::string, TaskTotals> totals;
        for (std::size_t i = 0; i < count; ++i)
        {
            const uint64_t start = frameStartNs(frames[i]);
            const uint64_t next = frameStartNs(frames[i + 1]);
            frameMs[i] = next > start ? static_cast<double>(next - start) / nsPerMs : 0.0;
            plotMs[i] = static_cast<float>(frameMs[i]);
            imguiMs[i] = static_cast<double>(::threading::taskDurationNs(frames[i], "ImGuiDraw")) / nsPerMs;
            viewportMs[i] = ::render::viewportFrameMs(plotMs[i], static_cast<float>(imguiMs[i]),
                                                      context.vsync, context.refreshHz);
            for (const TaskTime& time : taskTimes(frames[i]))
            {
                TaskTotals& task = totals.try_emplace(time.name).first->second;
                task.threadId = time.threadId;
                task.totalNs += time.ns;
                task.minNs = std::min(task.minNs, time.ns);
                task.maxNs = std::max(task.maxNs, time.ns);
                ++task.frames;
            }
        }

        // ---- frame ----
        const std::vector<std::size_t> hitches = ::render::history::findHitches(plotMs);
        nlohmann::json hitchList = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min(hitches.size(), maxHitches); ++i)
        {
            hitchList.push_back({{"frame", hitches[i]}, {"ms", round3(frameMs[hitches[i]])}});
        }

        std::vector<double> sorted = frameMs;
        std::sort(sorted.begin(), sorted.end());
        const auto p95Rank = static_cast<std::size_t>(std::ceil(percentile95 * static_cast<double>(count)));
        const double frameAvgMs = average(frameMs);
        const double viewportAvgMs = average(viewportMs);

        // ---- tasks ----
        const std::unordered_set<std::string> graphTasks(context.graph.taskNames.begin(), context.graph.taskNames.end());
        std::vector<std::pair<std::string, TaskTotals>> tasks(totals.begin(), totals.end());
        std::stable_sort(tasks.begin(), tasks.end(),
                         [](const auto& a, const auto& b) { return a.second.totalNs > b.second.totalNs; });

        const double measuredNs = std::accumulate(frameMs.begin(), frameMs.end(), 0.0) * nsPerMs;
        nlohmann::json taskList = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min(tasks.size(), top); ++i)
        {
            const auto& [name, task] = tasks[i];
            const char* kind = graphTasks.contains(name) ? "task" : task.threadId == 0 ? "stage" : "other";
            taskList.push_back({
                {"name", name},
                {"kind", kind},
                {"avgUs", round3(task.totalNs / static_cast<double>(task.frames) / nsPerUs)},
                {"minUs", round3(task.minNs / nsPerUs)},
                {"maxUs", round3(task.maxNs / nsPerUs)},
                {"percentOfFrame", measuredNs > 0.0 ? round3(task.totalNs / measuredNs * 100.0) : 0.0},
                {"frames", task.frames}
            });
        }

        const auto worst = static_cast<std::size_t>(
            std::distance(frameMs.begin(), std::max_element(frameMs.begin(), frameMs.end())));
        return {
            {"framesMeasured", count},
            {"frame", {
                {"fps", fpsJson(frameAvgMs)},
                {"avgMs", round3(frameAvgMs)},
                {"minMs", round3(sorted.front())},
                {"maxMs", round3(sorted.back())},
                {"medianMs", round3(::render::history::median(plotMs))},
                {"p95Ms", round3(sorted[p95Rank - 1])},
                {"hitchCount", hitches.size()},
                {"hitches", std::move(hitchList)}
            }},
            {"viewport", {
                {"fps", fpsJson(viewportAvgMs)},
                {"avgMs", round3(viewportAvgMs)},
                {"imguiDrawMs", round3(average(imguiMs))},
                {"vsync", context.vsync},
                {"refreshHz", context.refreshHz > 0 ? nlohmann::json(context.refreshHz) : nlohmann::json(nullptr)}
            }},
            {"tasks", std::move(taskList)},
            {"taskCount", tasks.size()},
            {"truncated", tasks.size() > top},
            {"worstFrame", worstFrameJson(frames[worst], frameMs[worst])}
        };
    }

    GpuSample readGpu()
    {
        const ::render::GpuPassStats& stats = ::render::GpuPassStats::instance();
        GpuSample sample;
        sample.published = stats.publishedFrames();  // before the history, which then holds at least these samples
        sample.available = stats.hasFrameGpuTime();
        sample.lastMs = stats.frameGpuMs();
        sample.emaMs = stats.emaFrameGpuMs();
        sample.historyMs = stats.frameMsHistory();
        sample.passes = stats.snapshot();
        return sample;
    }

    void dropOldGpuFrames(GpuSample& sample, uint64_t publishedBefore)
    {
        const uint64_t fresh = sample.published > publishedBefore ? sample.published - publishedBefore : 0;
        if (fresh == 0)
        {
            sample = {.published = sample.published};
            return;
        }
        if (fresh < sample.historyMs.size())
        {
            sample.historyMs.erase(sample.historyMs.begin(), sample.historyMs.end() - static_cast<std::ptrdiff_t>(fresh));
        }
    }

    nlohmann::json gpuReport(const GpuSample& sample, std::size_t frames, bool withPasses, std::size_t top)
    {
        nlohmann::json gpu{{"available", sample.available}, {"lastMs", nullptr}, {"avgMs", nullptr}, {"emaMs", nullptr}};
        if (sample.available)
        {
            const std::size_t used = std::min(frames, sample.historyMs.size());
            if (used > 0)
            {
                const std::vector<double> newest(sample.historyMs.end() - static_cast<std::ptrdiff_t>(used),
                                                 sample.historyMs.end());
                gpu["avgMs"] = round3(average(newest));
            }
            gpu["lastMs"] = round3(sample.lastMs);
            gpu["emaMs"] = round3(sample.emaMs);
        }
        if (!withPasses)
        {
            return gpu;
        }
        if (!sample.passes.valid)
        {
            gpu["passes"] = nullptr;
            return gpu;
        }

        std::vector<::render::GpuPassTiming> passes = sample.passes.passTimings;
        std::stable_sort(passes.begin(), passes.end(),
                         [](const auto& a, const auto& b) { return a.emaMs > b.emaMs; });
        nlohmann::json list = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min(passes.size(), top); ++i)
        {
            list.push_back({{"name", passes[i].name}, {"ms", round3(passes[i].ms)}, {"emaMs", round3(passes[i].emaMs)},
                            {"nested", passes[i].isAux}});
        }
        gpu["passes"] = std::move(list);
        gpu["passCount"] = passes.size();
        gpu["passesTotalMs"] = round3(sample.passes.totalMs);
        gpu["barriers"] = sample.passes.barrierCount;
        return gpu;
    }

    nlohmann::json structureJson(const events::threading::TaskGraphStructure& graph)
    {
        nlohmann::json edges = nlohmann::json::array();
        for (std::size_t before = 0; before < std::min(graph.adjacency.size(), graph.taskNames.size()); ++before)
        {
            for (const uint32_t after : graph.adjacency[before])
            {
                if (after < graph.taskNames.size())
                {
                    edges.push_back({{"before", graph.taskNames[before]}, {"after", graph.taskNames[after]}});
                }
            }
        }
        return {{"tasks", graph.taskNames}, {"edges", std::move(edges)}};
    }
}
