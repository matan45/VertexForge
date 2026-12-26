#include "CoreTools.hpp"
#include "ProfilerToolSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/EventDispatcher.hpp"
#include "events/project/ApplicationEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/threading/TaskGraphEvents.hpp"
#include "stats/GpuPassStats.hpp"
#include "threading/TaskProfiler.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// VK-1817: profiler_get and profiler_set.
namespace mcp::tools
{
    namespace
    {
        constexpr int64_t maxFrames = 100;  // N intervals need N + 1 frames of the profiler's 120-frame history
        constexpr int64_t defaultFrames = 60;
        constexpr int64_t maxTop = 100;
        constexpr int64_t defaultTop = 15;
        constexpr std::chrono::milliseconds toolTimeout{45000};
        static_assert(maxFrames + 1 <= static_cast<int64_t>(::threading::TaskProfiler::MAX_HISTORY));

        // Main thread only.
        profiling::ProfileContext readContext()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            profiling::ProfileContext profile;
            profile.graph = dispatcher.query(events::threading::GetTaskGraphStructureQuery{});
            profile.vsync = dispatcher.query(events::scene::GetRenderSettingsQuery{}).display.presentMode ==
                types::PresentMode::Fifo;
            profile.refreshHz = dispatcher.query(events::application::GetMonitorRefreshRateQuery{});
            return profile;
        }

        std::string summaryOf(const nlohmann::json& report)
        {
            const nlohmann::json& frame = report.at("frame");
            const nlohmann::json& viewport = report.at("viewport");
            const nlohmann::json& gpu = report.at("gpu");
            std::string text = std::format("Frame {:.2f} ms ({:.1f} FPS), viewport {:.1f} FPS",
                                           frame.at("avgMs").get<double>(),
                                           frame.at("fps").is_number() ? frame.at("fps").get<double>() : 0.0,
                                           viewport.at("fps").is_number() ? viewport.at("fps").get<double>() : 0.0);
            if (gpu.at("avgMs").is_number())
            {
                text += std::format(", GPU {:.2f} ms", gpu.at("avgMs").get<double>());
            }
            if (const nlohmann::json& tasks = report.at("tasks"); !tasks.empty())
            {
                text += std::format("; slowest task {} {:.2f} ms", tasks.front().at("name").get<std::string>(),
                                    tasks.front().at("avgUs").get<double>() / 1000.0);
            }
            return text + ".";
        }

        void registerProfilerGet(ToolRegistry& registry, const ToolContext& context)
        {
            ToolDef tool;
            tool.name = "profiler_get";
            tool.title = "Measure frame time and tasks";
            tool.description =
                "Measure how fast the editor runs: records the next 'frames' frames and returns frame time and FPS, GPU "
                "frame time and the CPU time of each frame task. frame = the editor's real frame rate; its hitches are "
                "frames longer than twice the median. viewport = the status bar's FPS: the frame without the editor UI "
                "(ImGuiDraw), never faster than the monitor when VSync is on; it approximates the standalone game. "
                "Profiling is on only during the call. frames:0 returns at once with the frames recorded so far, which "
                "needs profiler_set {enabled:true} beforehand (use it to look back at a hitch). Tasks run in parallel, so "
                "their percentages do not add up to 100. Kinds: stage (runs alone on the main thread before the tasks), "
                "task (a node of the frame graph), other (the render thread's SwapchainPresent, and timings inside a task "
                "such as AnimGather). GPU times cover the graphics queue only. Play mode runs scripts, physics and AI, so "
                "measure there for gameplay cost.";
            tool.inputSchema = closedObject({
                {"frames", schema::integerRange("Frames to measure (0-100). Default 60. 0 = the frames recorded so far.",
                                                0, maxFrames)},
                {"top", schema::integerRange("Tasks (and GPU passes) returned, slowest first (1-100). Default 15.", 1,
                                             maxTop)},
                {"structure", schema::boolean("Also return the frame graph: tasks and edges. Default false.")},
                {"gpuPasses", schema::boolean("Also time each GPU pass (costs some GPU time while measuring; use at least "
                                              "30 frames). Default false.")}
            });
            tool.affinity = ThreadAffinity::Worker;
            tool.timeout = toolTimeout;
            tool.readOnly = true;
            tool.handler = [context](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"frames", "top", "structure", "gpuPasses"}, "profiler_get");
                const ArgReader reader(args);
                const auto frames = static_cast<std::size_t>(reader.optIntInRange("frames", 0, maxFrames, defaultFrames));
                const auto top = static_cast<std::size_t>(reader.optIntInRange("top", 1, maxTop, defaultTop));
                const bool withStructure = reader.optBool("structure", false);
                const bool withPasses = reader.optBool("gpuPasses", false);

                auto& profiler = ::threading::TaskProfiler::instance();
                if (frames == 0 && !profiler.isSwitchedOn())
                {
                    return ToolResult::error("profiling is off, so no frames are recorded: call profiler_set "
                                             "{enabled:true} first, or pass frames > 0");
                }

                // The task fills a slot it shares by value: it may still run after a timeout here.
                auto profile = std::make_shared<profiling::ProfileContext>();
                context.runOnMain([profile]() -> nlohmann::json
                {
                    *profile = readContext();
                    return nullptr;
                });

                std::optional<::render::GpuPassCapture> gpuCapture;
                if (withPasses)
                {
                    gpuCapture.emplace();
                }

                const uint64_t gpuFramesBefore = ::render::GpuPassStats::instance().publishedFrames();
                const profiling::MeasureTiming timing;
                const std::vector<profiling::FrameSnapshot> recorded = frames == 0
                    ? profiling::framesAfter(profiler.getHistoryChronological(), 0)
                    : profiling::measureFrames(context, frames, timing);
                if (recorded.size() < 2)
                {
                    return ToolResult::error(frames == 0
                        ? std::string("fewer than 2 frames are recorded so far; try again in a moment")
                        : profiling::tooFewFramesError(recorded.size(), timing.deadline));
                }

                nlohmann::json report = profiling::cpuReport(recorded, *profile, top);
                const std::size_t measured = recorded.size() - 1;
                profiling::GpuSample gpu = profiling::readGpu();
                if (frames > 0)
                {
                    profiling::dropOldGpuFrames(gpu, gpuFramesBefore);
                }
                report["framesRequested"] = frames;
                report["gpu"] = profiling::gpuReport(gpu, measured, withPasses, top);
                report["profilingEnabled"] = profiler.isSwitchedOn();
                if (withStructure)
                {
                    report["structure"] = profiling::structureJson(profile->graph);
                }

                std::string note;
                if (frames > 0 && measured < frames)
                {
                    note = profiling::partialMeasureNote(measured, frames, timing.deadline);
                }
                const auto addNote = [&note](const char* text)
                {
                    note += note.empty() ? "" : " ";
                    note += text;
                };
                if (::render::GpuPassStats::instance().isUnsupported())
                {
                    addNote("This GPU has no timestamp queries, so there are no GPU times.");
                }
                else if (frames > 0 && !gpu.available)
                {
                    addNote("The viewport drew nothing while measuring (the editor window is minimized or the ViewPort "
                            "panel is hidden), so there are no GPU times.");
                }
                else if (withPasses && !gpu.passes.valid)
                {
                    addNote("No GPU pass timings arrived: measure at least 30 frames while the viewport is drawing.");
                }
                if (!note.empty())
                {
                    report["note"] = note;
                }
                const std::string summary = summaryOf(report);
                return reply(std::move(report), summary);
            };
            registry.add(std::move(tool));
        }

        void registerProfilerSet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "profiler_set";
            tool.title = "Switch the task profiler";
            tool.description =
                "Switch the task profiler on or off (the Profiling checkbox of the Task Graph Profiler window). "
                "profiler_get measures without it; switch it on only to keep a history of the last 120 frames that "
                "profiler_get {frames:0} can read later, for example after a hitch in Play mode. It costs a little time in "
                "every frame, so switch it off when done; switching it off clears the history. Session state, not "
                "undoable.";
            tool.inputSchema = closedObject({{"enabled", schema::boolean("true = record every frame")}}, {"enabled"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"enabled"}, "profiler_set");
                const bool enabled = ArgReader(args).requireBool("enabled");

                auto& dispatcher = events::EventDispatcher::instance();
                const bool previous = dispatcher.query(events::threading::IsTaskGraphProfilingEnabledQuery{});
                events::threading::SetTaskGraphProfilingEnabledCommand command;
                command.enabled = enabled;
                dispatcher.execute(command);

                return reply({{"enabled", enabled},
                              {"previous", previous},
                              {"recordedFrames", ::threading::TaskProfiler::instance().getHistory().size()}},
                             enabled ? "The task profiler is on." : "The task profiler is off.");
            };
            registry.add(std::move(tool));
        }
    }

    void registerProfilerTools(ToolRegistry& registry, const ToolContext& context)
    {
        registerProfilerGet(registry, context);
        registerProfilerSet(registry);
    }
}
