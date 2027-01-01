#include "CoreTools.hpp"
#include "NavigationToolSupport.hpp"
#include "SettingsTable.hpp"
#include "SubsystemDebugSupport.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/EventDispatcher.hpp"
#include "events/animation/AnimationBudgetEvents.hpp"
#include "events/audio/AudioSettingsEvents.hpp"
#include "events/audio/VoiceCaptureEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/navmesh/NavigationDebugEvents.hpp"
#include "events/render/RenderTextureEvents.hpp"
#include "events/scene/ComponentMediaEvents.hpp"
#include "events/vfx/VFXRuntimeEvents.hpp"
#include "events/vfx/VFXSequenceRuntimeEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "world/WorldTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

// VK-1818: what the editor's subsystem debug windows show, for an agent: vfx_debug_get / vfx_debug_set_budget,
// animation_debug_get, audio_debug_get / audio_debug_set, rtt_debug_get, streaming_debug_get and
// navigation_debug_get. Every read copies counters or a bounded list on the main thread, so none waits for a frame.
// The two setters change session state of the editor: they work in any mode and are neither saved nor undoable.
namespace mcp::tools
{
    namespace
    {
        namespace vfxruntime = services::events::vfxruntime;

        constexpr int64_t defaultListSize = 32;
        constexpr int64_t defaultSectorListSize = 64;

        // Group ids are counted up from 1; this is the largest integer every JSON client keeps exact.
        constexpr int64_t maxGroupId = 9007199254740991;

        bool isPlaying()
        {
            return events::EventDispatcher::instance().query(events::editor::IsPlayModeQuery{});
        }

        std::size_t maxArgument(const nlohmann::json& args, int64_t largest, int64_t fallback)
        {
            return static_cast<std::size_t>(ArgReader(args).optIntInRange("max", 1, largest, fallback));
        }

        // "3 effects", "1 effect"
        std::string counted(std::size_t count, const char* singular)
        {
            return std::to_string(count) + " " + singular + (count == 1 ? "" : "s");
        }

        // The note belongs to the answer a client that shows only the text sees.
        ToolResult replyWithNote(nlohmann::json out, std::string summary)
        {
            if (const auto note = out.find("note"); note != out.end())
            {
                summary += " " + note->get<std::string>();
            }
            return reply(std::move(out), std::move(summary));
        }

        // ------------------------------------------------------------------
        // vfx_debug_get / vfx_debug_set_budget
        // ------------------------------------------------------------------

        void registerVfxDebugGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "vfx_debug_get";
            tool.title = "VFX runtime stats";
            tool.description =
                "Read the VFX runtime's budgets and live effects: budget {emitters {active, max}, particles {reserved, "
                "max, fragmentationPercent}, pool {warm, inUse, total}, lod {full, half, quarter, drain}, culled, "
                "throttled, cullDistance (metres; null = no global limit, though an effect's quality profile can still "
                "set its own), events {processed, raised, budget, dropped}, channels {listeners, requests, accepted, "
                "droppedByRing, droppedByParticles, budget}, significance {maxLiveInstances (0 = no limit), stopped}}, "
                "qualityTier, combos, instances (most reserved particles first: id, asset (null = the built-in default "
                "effect), entity (null = no component: a script, a combo, a plugin or a parent effect spawned it), "
                "position, particles, active, stopped (by the live limit), inFrustum, lod, priority, loop, persistent) "
                "and warnings (the last 64 different ones, latest first, each with its count). Counters such as "
                "culled, events and stopped are those of the last VFX tick; in Edit mode effects tick only while a "
                "preview runs. vfx_debug_set_budget limits the live instances.";
            tool.inputSchema = closedObject({
                {"max", schema::integerRange("Maximum instances and maximum warnings returned. Default 32.", 1, 512)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"max"}, "vfx_debug_get");
                const std::size_t max = maxArgument(args, 512, defaultListSize);

                auto& dispatcher = events::EventDispatcher::instance();
                subsystemdebug::VfxState state;
                state.playMode = isPlaying();
                state.budget = dispatcher.query(vfxruntime::GetVFXBudgetStatsQuery{});
                state.cull = dispatcher.query(vfxruntime::GetVFXCullStateQuery{});
                state.qualityTier = dispatcher.query(vfxruntime::GetVFXQualityTierQuery{});
                state.combos = dispatcher.query(services::events::vfxsequence::GetVFXComboStatsQuery{});
                state.instances = dispatcher.query(vfxruntime::GetVFXInstancesQuery{});
                state.warnings = dispatcher.query(vfxruntime::GetVFXRecentWarningsQuery{}).warnings;

                std::string summary = counted(state.instances.size(), "live effect") + ", " +
                    std::to_string(state.budget.activeEmitters) + " of " + std::to_string(state.budget.maxEmitters) +
                    " emitters, " + std::to_string(state.budget.allocatedParticles) + " of " +
                    std::to_string(state.budget.maxParticles) + " particles reserved, " +
                    counted(state.warnings.size(), "warning") + ".";
                return replyWithNote(subsystemdebug::vfxJson(std::move(state), max, tryTerrainProjectRoot()),
                                     std::move(summary));
            };
            registry.add(std::move(tool));
        }

        void registerVfxDebugSetBudget(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "vfx_debug_set_budget";
            tool.title = "Set live VFX limit";
            tool.description =
                "Limit how many effect instances may emit at once, for performance tests (the VFX Debug Stats window's "
                "\"Max live instances\"). Above the limit the engine stops the least significant one-shot effects that "
                "scripts, combos or plugins spawned from emitting: their live particles fade out. Effects of a VFX "
                "component, looping and camera-relative effects, event channels and effects of Critical priority are "
                "never stopped, so the count can stay above the limit. 0 = no limit. Applies from the next VFX tick, "
                "lasts until the editor closes, is not saved with the scene and not undoable: set it back to 0 when "
                "done. Returns {maxLiveInstances, previous, changed, emitters {active, max}}.";
            tool.inputSchema = closedObject({
                {"maxLiveInstances", schema::integerRange("Live effect instances allowed. 0 = no limit.", 0,
                                                          std::numeric_limits<int32_t>::max())}
            }, {"maxLiveInstances"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"maxLiveInstances"}, "vfx_debug_set_budget");
                const uint32_t limit = static_cast<uint32_t>(ArgReader(args).requireIntInRange(
                    "maxLiveInstances", 0, std::numeric_limits<int32_t>::max()));

                auto& dispatcher = events::EventDispatcher::instance();
                const uint32_t previous = dispatcher.query(vfxruntime::GetVFXBudgetStatsQuery{}).maxLiveInstances;
                if (previous != limit)
                {
                    vfxruntime::SetVFXSignificanceBudgetCommand command;
                    command.budget = limit;
                    dispatcher.execute(command);
                }
                const vfxruntime::VFXBudgetStatsResult stats = dispatcher.query(vfxruntime::GetVFXBudgetStatsQuery{});
                if (stats.maxLiveInstances != limit)
                {
                    return ToolResult::error("The limit was not set: the VFX renderer is not running.");
                }

                nlohmann::json out{
                    {"maxLiveInstances", limit},
                    {"previous", previous},
                    {"changed", previous != limit},
                    {"emitters", {{"active", stats.activeEmitters}, {"max", stats.maxEmitters}}}
                };
                if (limit > 0 && stats.maxEmitters > 0 && limit >= stats.maxEmitters)
                {
                    out["note"] = "At or above the emitter pool (" + std::to_string(stats.maxEmitters) +
                        "): nothing will ever be stopped.";
                }
                return replyWithNote(std::move(out),
                                     limit == 0 ? std::string("Live effects are not limited.")
                                                : "At most " + counted(limit, "live effect") + " may emit.");
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // animation_debug_get
        // ------------------------------------------------------------------

        void registerAnimationDebugGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "animation_debug_get";
            tool.title = "Animation stats";
            tool.description =
                "Read how many animators run and how often they are posed: animators (total) and, for the last Play "
                "frame, onScreen, offScreen, idle (paused or without a clip) and lod (per level: animators, "
                "fromDistance in metres, poseEveryFrames; null = posed once, then held; animators whose pose physics "
                "reads or that steer an agent stay at level 0). Every playing animator advances every frame, off screen "
                "too: the LOD only decides how often its pose is computed. lastFrame is null in Edit mode, where no "
                "animator runs. For one entity's states and parameters use animation_get_runtime_state.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "animation_debug_get");
                auto& dispatcher = events::EventDispatcher::instance();
                const auto stats = dispatcher.query(services::events::animation::GetAnimationBudgetStatsQuery{});
                const auto lod = dispatcher.query(services::events::animation::GetAnimationLODConfigQuery{});

                nlohmann::json out = subsystemdebug::animationJson(isPlaying(), stats, lod);
                std::string summary = counted(stats.totalAnimators, "animator");
                if (const nlohmann::json& frame = out["lastFrame"]; !frame.is_null())
                {
                    summary += ": " + frame["onScreen"].dump() + " on screen, " + frame["offScreen"].dump() +
                        " off screen, " + frame["idle"].dump() + " idle";
                }
                return replyWithNote(std::move(out), summary + ".");
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // audio_debug_get / audio_debug_set
        // ------------------------------------------------------------------

        void registerAudioDebugGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "audio_debug_get";
            tool.title = "Active sounds";
            tool.description =
                "Read what is playing: counts {real, maxReal (null = no limit), virtual} (virtual = lost the voice "
                "budget, silent until revived) and, while capture is on, voices (loudest first: handle (text), path, bus, "
                "kind 2D | 3D | Stream | Virtual, level (estimated, linear, before effects), levelDb (null = silent), priority "
                "(lower = more important) and priorityLabel, playing (false = paused, still holding its slot), position "
                "and distance (null for 2D and streams), time in seconds), streams and byBus (both null while capture is "
                "off). The voice list needs capture: switch it on with audio_debug_set {voiceDebug:true} (or open Debug > "
                "Audio Debug) and read again; counts work without it. Sounds play in Play mode and when a sound is "
                "auditioned in Edit mode. 'note' says why the list is empty.";
            tool.inputSchema = closedObject({
                {"max", schema::integerRange("Maximum voices returned. Default 32.", 1, 512)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"max"}, "audio_debug_get");
                const std::size_t max = maxArgument(args, 512, defaultListSize);

                auto& dispatcher = events::EventDispatcher::instance();
                subsystemdebug::AudioState state;
                state.playMode = isPlaying();
                state.capture = dispatcher.query(events::audio::GetVoiceCaptureStateQuery{});
                state.counts = dispatcher.query(events::audio::GetVoiceCountQuery{});
                state.voices = dispatcher.query(events::audio::GetActiveVoicesQuery{});

                std::string summary = std::to_string(state.counts.realVoices) + " real and " +
                    std::to_string(state.counts.virtualVoices) + " virtual voice(s), " +
                    std::to_string(state.voices.size()) + " captured.";
                return replyWithNote(subsystemdebug::audioJson(std::move(state), max, tryTerrainProjectRoot()),
                                     std::move(summary));
            };
            registry.add(std::move(tool));
        }

        void registerAudioDebugSet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "audio_debug_set";
            tool.title = "Switch voice capture";
            tool.description =
                "Switch the per-voice capture behind audio_debug_get's list on or off. It costs the audio thread a "
                "little while on (rows 10 times a second). The editor's Audio Debug window switches its own capture: "
                "switching yours off never empties an open window. Lasts until switched off or until the MCP server "
                "stops or restarts; not undoable. Returns {voiceDebug, changed, capture {on, editorWindow, agent}}.";
            tool.inputSchema = closedObject({
                {"voiceDebug", schema::boolean("true = capture the active voices")}
            }, {"voiceDebug"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"voiceDebug"}, "audio_debug_set");
                const bool enabled = ArgReader(args).requireBool("voiceDebug");

                auto& dispatcher = events::EventDispatcher::instance();
                const bool before = dispatcher.query(events::audio::GetVoiceCaptureStateQuery{}).agent;
                events::audio::SetAgentVoiceCaptureCommand command;
                command.enabled = enabled;
                if (!dispatcher.execute(command))
                {
                    return ToolResult::error("No audio device is open: there is nothing to capture.");
                }
                const events::audio::VoiceCaptureState capture =
                    dispatcher.query(events::audio::GetVoiceCaptureStateQuery{});

                std::string summary = enabled ? "Voice capture is on; audio_debug_get lists the voices."
                                              : "Your voice capture is off.";
                if (!enabled && capture.editorWindow)
                {
                    summary += " The open Audio Debug window keeps capturing.";
                }
                return reply(nlohmann::json{{"voiceDebug", enabled}, {"changed", before != capture.agent},
                                            {"capture", subsystemdebug::captureJson(capture)}},
                             std::move(summary));
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // rtt_debug_get
        // ------------------------------------------------------------------

        void registerRttDebugGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "rtt_debug_get";
            tool.title = "Active render textures";
            tool.description =
                "List the live render textures (minimaps, mirrors, monitors) in render order: id, entity and name of the "
                "RenderTexture component that owns it (null = no entity owns it; it is destroyed in the next frame), "
                "width, height, updateMode EveryFrame | OnDemand | FixedInterval, priority (lower renders first), enabled, "
                "drawn (false also while its entity is switched off or it has no camera) and state: rendered (drawn in the last Play frame), idle (kept from an earlier frame), pending (not drawn yet), disabled. "
                "everyFrame {active, advisedMax}: each EveryFrame texture draws the whole scene again. Cameras and "
                "scripts create render textures in Play mode, so the list is normally empty in Edit mode.";
            tool.inputSchema = closedObject({
                {"max", schema::integerRange("Maximum textures returned. Default 32.", 1, 256)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"max"}, "rtt_debug_get");
                const std::size_t max = maxArgument(args, 256, defaultListSize);

                auto& dispatcher = events::EventDispatcher::instance();
                subsystemdebug::RenderTextureState state;
                state.playMode = isPlaying();
                state.textures = dispatcher.query(services::events::rendertexture::GetActiveRenderTexturesQuery{});
                if (!state.textures.empty())
                {
                    for (const services::EntityData& entity :
                         navtool::entitiesWith(services::ComponentTypeId::RenderTexture))
                    {
                        events::scene::GetRenderTextureDataQuery query;
                        query.entity = entity.handle;
                        const std::optional<services::RenderTextureData> data = dispatcher.query(query);
                        if (data.has_value() && data->runtimeTextureId != 0)
                        {
                            state.owners[data->runtimeTextureId] = {entity.handle, entity.name};
                        }
                    }
                }

                std::string summary = counted(state.textures.size(), "live render texture") + ".";
                return replyWithNote(subsystemdebug::renderTexturesJson(std::move(state), max), std::move(summary));
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // streaming_debug_get
        // ------------------------------------------------------------------

        void registerStreamingDebugGet(ToolRegistry& registry)
        {
            constexpr int64_t lastGrid = world::kMaxGrids - 1;

            ToolDef tool;
            tool.name = "streaming_debug_get";
            tool.title = "World streaming stats";
            tool.description =
                "Read World-mode sector streaming for one grid: grid {index, count, name, center (sector [x, z] the ring "
                "is built around), sectorWorldSize, radii in sectors {load, prefetch, unload}, limits per frame, "
                "overrideActive, paused, burstFramesRemaining}, ring {radius, clamped, states (existing sectors per state "
                "inside the ring), dirty, hlodCovered}, sources (camera first), sectors (nearest first; sectors of the "
                "ring that exist or are covered by an HLOD proxy: x, z, state (null = no such sector, only the proxy), "
                "dirty, distance in sectors, hlodTier) and memory of the whole world, all grids (loadedSectors, prefetch, "
                "hlod: use, cap (null = unlimited), evictions since the world opened). An eviction count that keeps "
                "growing means the cap is too small for the ring. {worldMode:false} without an open world. Works in any "
                "mode.";
            tool.inputSchema = closedObject({
                {"grid", schema::integerRange("World grid. Default 0 (the primary grid).", 0, lastGrid)},
                {"max", schema::integerRange("Maximum sectors and maximum sources returned. Default 64.", 1, 1024)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "max"}, "streaming_debug_get");
                const int64_t grid = ArgReader(args).optIntInRange("grid", 0, lastGrid, 0);
                const std::size_t max = maxArgument(args, 1024, defaultSectorListSize);

                auto& dispatcher = events::EventDispatcher::instance();
                if (!dispatcher.query(events::world::IsWorldModeQuery{}))
                {
                    const char* note = "No world is open: the scene does not stream.";
                    return reply(nlohmann::json{{"worldMode", false}, {"playMode", isPlaying()}, {"note", note}}, note);
                }

                subsystemdebug::StreamingState state;
                state.playMode = isPlaying();
                events::world::GetStreamingRingQuery ring;
                ring.gridIndex = static_cast<uint8_t>(grid);
                state.ring = dispatcher.query(ring);
                events::world::GetWorldStreamingStatsQuery config;
                config.gridIndex = static_cast<uint8_t>(grid);
                state.config = dispatcher.query(config);
                state.memory = dispatcher.query(events::world::GetSectorPrefetchStatsQuery{});

                nlohmann::json out = subsystemdebug::streamingJson(std::move(state), grid, max);
                const nlohmann::json& states = out["ring"]["states"];
                std::string summary = "Grid " + std::to_string(grid) + " around sector " + out["grid"]["center"].dump() +
                    ": " + states["loaded"].dump() + " loaded, " + states["loading"].dump() + " loading, " +
                    states["prefetched"].dump() + " prefetched, " + states["unloaded"].dump() + " unloaded.";
                return replyWithNote(std::move(out), std::move(summary));
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // navigation_debug_get
        // ------------------------------------------------------------------

        void registerNavigationDebugGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "navigation_debug_get";
            tool.title = "Crowd and group movement";
            tool.description =
                "Read the navmesh movement that is running: crowd {agents, moving (have a target), suspended (their tile "
                "streamed out), rebuilding (a scene bake replaces the crowd), waiting (moves the new crowd will get when "
                "that bake ends)}, agents (stuck first: entity, name, position of the feet, velocity, speed, maxSpeed, "
                "target, distanceToTarget, stuckSeconds, group) and groups (a group move started by a script: id, "
                "destination, formation, members, arrived, corridor {waypoints, length}). Pass 'group' for one group: "
                "only its agents, plus corridor.points and memberList, which are lists like agents ({total, returned, "
                "truncated, items}). A group disappears when all its members arrived; a lone agent that cannot move "
                "for its stuck time (0.5 s by default) gives up its target, a group member asks for a new group path. "
                "Agents join the crowd in Play mode, with their first destination. The navmesh itself (tiles, polygons, "
                "bounds) and each agent's placement are in navmesh_get_info.";
            tool.inputSchema = closedObject({
                {"group", schema::integerRange("One group move, by id.", 1, maxGroupId)},
                {"max", schema::integerRange("Maximum items of each list: agents, groups and, with 'group', "
                                             "corridor.points and memberList. Default 32.", 1, 512)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"group", "max"}, "navigation_debug_get");
                const ArgReader reader(args);
                const std::size_t max = maxArgument(args, 512, defaultListSize);
                std::optional<uint64_t> group;
                if (reader.has("group"))
                {
                    group = static_cast<uint64_t>(reader.requireIntInRange("group", 1, maxGroupId));
                }

                nlohmann::json out = subsystemdebug::navigationJson(
                    isPlaying(),
                    events::EventDispatcher::instance().query(events::navmesh::GetNavigationDebugQuery{}), group, max,
                    [](const services::EntityHandle& entity) -> nlohmann::json
                    {
                        const std::optional<services::EntityData> data = findEntity(entity);
                        return data.has_value() ? nlohmann::json(data->name) : nlohmann::json(nullptr);
                    });
                std::string summary = out["crowd"]["agents"].dump() + " crowd agent(s), " +
                    out["crowd"]["moving"].dump() + " moving";
                summary += group.has_value() ? "; group " + std::to_string(*group) + " has " +
                                                   out["groups"]["items"][0]["members"].dump() + " member(s), " +
                                                   out["groups"]["items"][0]["arrived"].dump() + " arrived."
                                             : "; " + out["groups"]["total"].dump() + " group move(s).";
                return replyWithNote(std::move(out), std::move(summary));
            };
            registry.add(std::move(tool));
        }
    }

    void registerSubsystemDebugTools(ToolRegistry& registry, const ToolContext&)
    {
        registerVfxDebugGet(registry);
        registerVfxDebugSetBudget(registry);
        registerAnimationDebugGet(registry);
        registerAudioDebugGet(registry);
        registerAudioDebugSet(registry);
        registerRttDebugGet(registry);
        registerStreamingDebugGet(registry);
        registerNavigationDebugGet(registry);
    }
}
