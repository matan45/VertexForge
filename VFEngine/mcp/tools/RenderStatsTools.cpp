#include "CoreTools.hpp"
#include "RenderStatsToolSupport.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/EventDispatcher.hpp"
#include "events/render/BillboardEvents.hpp"
#include "events/render/LightStreamingEvents.hpp"
#include "events/render/PipelineWarmupEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "types/ShadowPolicy.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// VK-1816: the numbers of the editor's Culling Stats, Render settings (shadows) and Light Streaming windows.
// Every handler runs in the MCP drain, where the render thread is idle, so what that thread counted during the
// last frame is safe to read. Nothing here waits for the GPU or for a frame.
namespace mcp::tools
{
    namespace
    {
        constexpr int64_t defaultMaxLights = 64;
        constexpr int64_t longestLightList = 1024;

        void registerStatsCulling(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "stats_culling";
            tool.title = "Read culling and draw-call stats";
            tool.description =
                "Read the numbers of the editor's Culling Stats window: per-camera state, BVH sizes, GPU-driven mesh and "
                "meshlet culling, terrain tiles and meshlets, water, texture streaming, draw calls per category and "
                "command-recording status. Cheap: it never waits for the GPU. The GPU counters are those of the newest "
                "completed main-view frame, about two frames behind the last one recorded; 'describes' says how old each "
                "group is, so visible + culled may not add up to totalObjects right after a change. To compare before "
                "and after a change, call viewport_screenshot in between so that frames are rendered. "
                "terrain.drawHealth.alarm = true means terrain is submitted but its task shader does nothing, so it is "
                "probably invisible. Names ending in Us are microseconds. Works in Edit and Play mode.";
            nlohmann::json sections = schema::array(
                {{"type", "string"}, {"enum", renderstats::cullingSectionNames()}}, "Only these sections. Default: all.");
            sections["minItems"] = 1;
            tool.inputSchema = closedObject({{"sections", std::move(sections)}});
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"sections"}, "stats_culling");
                const std::vector<std::string> asked = renderstats::parseSections(ArgReader(args));
                auto& dispatcher = events::EventDispatcher::instance();

                services::CullingDebugStats stats;
                if (std::any_of(asked.begin(), asked.end(), [](const std::string& name) { return name != "gpuPipeline"; }))
                {
                    stats = dispatcher.query(events::render::GetCullingStatsQuery{});
                }
                services::TerrainDrawHealth health;
                if (renderstats::wants(asked, "terrain"))
                {
                    health = dispatcher.query(events::render::GetTerrainDrawHealthQuery{});
                }
                services::GPUPipelineStatus pipeline;
                if (renderstats::wants(asked, "gpuPipeline"))
                {
                    pipeline = dispatcher.query(events::render::GetGPUPipelineStatusQuery{});
                }
                return reply(renderstats::cullingJson(stats, health, pipeline, asked),
                             renderstats::cullingSummary(stats, health, asked));
            };
            registry.add(std::move(tool));
        }

        void registerStatsShadows(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "stats_shadows";
            tool.title = "Read shadow stats";
            tool.description =
                "Read the shadow numbers of the Render settings window: the virtual shadow map page pool and page cache, "
                "page streaming, the shadowed lights, and the ray-traced shadow timings and memory. enabled / "
                "rayTraced.enabled are the scene's saved switches: when shadows are off the page counters keep the "
                "values of the last frame that had shadows ('warnings' says so), and with rayTraced.enabled false the "
                "ray-traced numbers are defaults or old. streaming.pendingPages above 0 means shadow pages are still "
                "waiting for the per-frame budget or for a free tile, which shows as shadows popping in. perLight lists "
                "the lights with the most pages first. Utilizations are ratios (0-1). Works in Edit and Play mode.";
            tool.inputSchema = closedObject({
                {"maxLights", schema::integerRange("Longest perLight list. Default 64.", 0, longestLightList)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"maxLights"}, "stats_shadows");
                const auto maxLights = static_cast<std::size_t>(
                    ArgReader(args).optIntInRange("maxLights", 0, longestLightList, defaultMaxLights));

                auto& dispatcher = events::EventDispatcher::instance();
                const types::RenderSettings settings = dispatcher.query(events::scene::GetRenderSettingsQuery{});
                const services::ShadowStats shadow = dispatcher.query(events::render::GetShadowStatsQuery{});
                const renderstats::ShadowStreamingStats streaming =
                    dispatcher.query(events::render::lightstreaming::GetShadowStreamingStatsQuery{});
                const types::RTShadowStats rayTraced = dispatcher.query(events::render::GetRTShadowStatsQuery{});

                const bool enabled = types::shadowsRendered(settings.shadows);
                nlohmann::json out = renderstats::shadowsJson(shadow, streaming, rayTraced, enabled,
                                                              settings.rtShadows.enabled, maxLights);
                const std::string summary = std::string(enabled ? "" : "Shadows are off. ") +
                                            std::to_string(shadow.activeShadowCasters) + " shadow casters, " +
                                            std::to_string(shadow.renderedPages) + " of " +
                                            std::to_string(shadow.totalPages) + " pages rendered, " +
                                            std::to_string(streaming.pendingPages) + " pending; ray-traced shadows " +
                                            (settings.rtShadows.enabled ? "on." : "off.");
                return reply(std::move(out), summary);
            };
            registry.add(std::move(tool));
        }

        void registerStatsLights(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "stats_lights";
            tool.title = "Read light streaming stats";
            tool.description =
                "Read light streaming (the Light Streaming window): how many point and spot lights the World-mode sectors "
                "registered, how many are active, how many the budget excluded, and the budget and priority config. "
                "running = false means the engine has not started light streaming: the counts are then 0 and the config "
                "shown is only the default. Light CULLING counts are in stats_culling, section gpuDriven (totalLights, "
                "lightsCulledBy...). Change the config with lights_streaming_set. Works in Edit and Play mode.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "stats_lights");
                auto& dispatcher = events::EventDispatcher::instance();
                const bool running = dispatcher.query(events::render::lightstreaming::IsLightStreamingRunningQuery{});
                const renderstats::LightStreamingStats stats =
                    dispatcher.query(events::render::lightstreaming::GetLightStreamingStatsQuery{});
                const renderstats::LightStreamingConfig config =
                    dispatcher.query(events::render::lightstreaming::GetLightStreamingConfigQuery{});

                const uint32_t registered = stats.registeredPointLights + stats.registeredSpotLights;
                const uint32_t active = stats.activePointLights + stats.activeSpotLights;
                const std::string summary = running
                    ? std::to_string(active) + " of " + std::to_string(registered) + " streamed lights active, " +
                          std::to_string(stats.excludedByBudget) + " excluded by the budget."
                    : std::string("Light streaming is not running.");
                return reply(renderstats::lightsJson(running, stats, config), summary);
            };
            registry.add(std::move(tool));
        }

        void registerLightsStreamingSet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "lights_streaming_set";
            tool.title = "Set light streaming config";
            tool.description =
                "Change the light streaming budget and priority weights, like the Light Streaming window. A partial "
                "update over the current config; reset:true starts from the defaults. Session state: never saved with "
                "the scene, not undoable. Fails when light streaming is not running (stats_lights: running). Works in "
                "Edit and Play mode. Returns {changed, diff, config}.";
            tool.inputSchema = env::schemaJson(renderstats::lightStreamingTable(),
                                               "The keys to change; every other key keeps its value.");
            tool.inputSchema["properties"]["reset"] =
                schema::boolean("true = start from the default config, then apply the other keys.");
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                const env::SectionTable<renderstats::LightStreamingConfig>& table = renderstats::lightStreamingTable();
                const bool reset = ArgReader(args).optBool("reset", false);
                nlohmann::json patch = args.is_null() ? nlohmann::json::object() : args;
                if (patch.is_object())
                {
                    patch.erase("reset");
                    if (patch.empty() && !reset)
                    {
                        throw ArgError("nothing to change: pass a config key or reset:true");
                    }
                }

                // A bad argument is reported whether or not light streaming runs.
                auto& dispatcher = events::EventDispatcher::instance();
                const renderstats::LightStreamingConfig before =
                    dispatcher.query(events::render::lightstreaming::GetLightStreamingConfigQuery{});
                const renderstats::LightStreamingConfig base = reset ? renderstats::LightStreamingConfig{} : before;
                const renderstats::LightStreamingConfig staged =
                    env::strictPatch(table, base, env::dropUnchanged(table, base, patch, ""), "");
                if (!dispatcher.query(events::render::lightstreaming::IsLightStreamingRunningQuery{}))
                {
                    return ToolResult::error("light streaming is not running in this editor, so the config would have no "
                                             "effect; nothing was changed");
                }

                const bool changed = !env::diffJson(table, before, staged).empty();
                if (changed)
                {
                    events::render::lightstreaming::SetLightStreamingConfigCommand command;
                    command.config = staged;
                    dispatcher.execute(command);
                }
                const renderstats::LightStreamingConfig after =
                    dispatcher.query(events::render::lightstreaming::GetLightStreamingConfigQuery{});
                nlohmann::json diff = env::diffJson(table, before, after);
                const std::string summary = changed
                    ? "Changed " + std::to_string(diff.size()) + " light streaming value(s)."
                    : std::string("Light streaming already had this config.");
                return reply({{"changed", changed}, {"diff", std::move(diff)}, {"config", env::toJson(table, after)}},
                             summary);
            };
            registry.add(std::move(tool));
        }

        void registerStatsRenderMisc(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "stats_render_misc";
            tool.title = "Read billboard and pipeline warm-up stats";
            tool.description =
                "Read the GPU billboard (world marker) counts and the progress of the graphics-pipeline warm-up that "
                "starts when a scene loads. While pipelineWarmup.active is true, frames may still hitch and other "
                "timings are not representative. visibleInstances is what the last frame submitted; billboards are "
                "culled on the GPU without a counter. Works in Edit and Play mode.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "stats_render_misc");
                auto& dispatcher = events::EventDispatcher::instance();
                const services::BillboardRenderStats billboards =
                    dispatcher.query(events::render::GetBillboardStatsQuery{});
                const services::PipelineWarmupStats warmup =
                    dispatcher.query(events::render::GetPipelineWarmupStatsQuery{});
                const std::string summary = std::to_string(billboards.totalInstances) + " billboards; pipeline warm-up " +
                                            std::to_string(warmup.completed) + " of " + std::to_string(warmup.total) +
                                            (warmup.active ? ", still running." : ", not running.");
                return reply(renderstats::miscJson(billboards, warmup), summary);
            };
            registry.add(std::move(tool));
        }
    }

    void registerRenderStatsTools(ToolRegistry& registry, const ToolContext&)
    {
        registerStatsCulling(registry);
        registerStatsShadows(registry);
        registerStatsLights(registry);
        registerLightsStreamingSet(registry);
        registerStatsRenderMisc(registry);
    }
}
