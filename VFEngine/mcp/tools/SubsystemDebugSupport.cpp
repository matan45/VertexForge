#include "SubsystemDebugSupport.hpp"

#include "NavigationToolSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"
#include "VFXToolSupport.hpp"

#include "data/RenderTextureDebugRules.hpp"
#include "navigation/FormationSlots.hpp"
#include "rendertexture/RenderTextureTypes.hpp"
#include "types/AudioVoiceRows.hpp"

#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <span>
#include <stdexcept>
#include <tuple>

namespace mcp::tools::subsystemdebug
{
    namespace
    {
        using json = nlohmann::json;

        // The engine's "0 = no limit".
        json capJson(uint64_t cap)
        {
            return cap == 0 ? json(nullptr) : json(cap);
        }

        const char* qualityTierName(vfx::VFXQualityTier tier)
        {
            switch (tier)
            {
            case vfx::VFXQualityTier::Low: return "Low";
            case vfx::VFXQualityTier::Medium: return "Medium";
            case vfx::VFXQualityTier::High: return "High";
            case vfx::VFXQualityTier::Ultra: return "Ultra";
            }
            return "unknown";
        }

        const char* priorityName(services::VFXEmitterPriority priority)
        {
            switch (priority)
            {
            case services::VFXEmitterPriority::Critical: return "Critical";
            case services::VFXEmitterPriority::High: return "High";
            case services::VFXEmitterPriority::Normal: return "Normal";
            case services::VFXEmitterPriority::Low: return "Low";
            }
            return "unknown";
        }

        const char* updateModeName(uint8_t mode)
        {
            switch (static_cast<rendertexture::UpdateMode>(mode))
            {
            case rendertexture::UpdateMode::EveryFrame: return "EveryFrame";
            case rendertexture::UpdateMode::OnDemand: return "OnDemand";
            case rendertexture::UpdateMode::FixedInterval: return "FixedInterval";
            }
            return "unknown";
        }

        const char* sectorStateName(world::SectorState state)
        {
            switch (state)
            {
            case world::SectorState::Unloaded: return "unloaded";
            case world::SectorState::Loading: return "loading";
            case world::SectorState::Loaded: return "loaded";
            case world::SectorState::Unloading: return "unloading";
            case world::SectorState::Prefetching: return "prefetching";
            case world::SectorState::Prefetched: return "prefetched";
            }
            return "unknown";
        }

        const char* targetStateName(world::SectorTargetState state)
        {
            switch (state)
            {
            case world::SectorTargetState::Unloaded: return "unloaded";
            case world::SectorTargetState::Prefetched: return "prefetched";
            case world::SectorTargetState::Activated: return "activated";
            }
            return "unknown";
        }

        const char* formationName(navigation::FormationKind kind)
        {
            switch (kind)
            {
            case navigation::FormationKind::Grid: return "Grid";
            case navigation::FormationKind::Line: return "Line";
            case navigation::FormationKind::Wedge: return "Wedge";
            case navigation::FormationKind::Column: return "Column";
            case navigation::FormationKind::Box: return "Box";
            }
            return "unknown";
        }

        json assetJson(const std::optional<std::filesystem::path>& root, const std::string& path)
        {
            return path.empty() ? json(nullptr) : json(vfxtool::projectPath(root, path));
        }

        void addNote(json& out, const std::string& note)
        {
            if (!note.empty())
            {
                out["note"] = note;
            }
        }

        // ------------------------------------------------------------------
        // VFX
        // ------------------------------------------------------------------

        json vfxBudgetJson(const services::events::vfxruntime::VFXBudgetStatsResult& budget,
                           const services::events::vfxruntime::VFXCullStateResult& cull)
        {
            // Not budget.vfxCullDistance: the renderer reports the configured distance there even while distance
            // culling is off.
            const bool distanceCulled = cull.distanceCullEnabled && cull.maxDrawDistance > 0.0f;
            return {
                {"emitters", {{"active", budget.activeEmitters}, {"max", budget.maxEmitters}}},
                {"particles", {{"reserved", budget.allocatedParticles}, {"max", budget.maxParticles},
                               {"fragmentationPercent", env::floatJson(budget.fragmentationPercent)}}},
                {"pool", {{"warm", budget.poolWarmSlots}, {"inUse", budget.poolUsedSlots},
                          {"total", budget.poolTotalSlots}}},
                {"lod", {{"full", budget.lodCounts[0]}, {"half", budget.lodCounts[1]},
                         {"quarter", budget.lodCounts[2]}, {"drain", budget.lodCounts[3]}}},
                {"culled", budget.culledEmitters},
                {"throttled", budget.throttledEmitters},
                {"cullDistance", distanceCulled ? env::floatJson(cull.maxDrawDistance) : json(nullptr)},
                {"events", {{"processed", budget.eventsThisFrame}, {"raised", budget.rawEventsThisFrame},
                            {"budget", budget.eventBudget}, {"dropped", budget.eventsDropped}}},
                {"channels", {{"listeners", budget.channelListeners}, {"requests", budget.channelRawRequests},
                              {"accepted", budget.channelAcceptedRequests},
                              {"droppedByRing", budget.channelRingDroppedRequests},
                              {"droppedByParticles", budget.channelParticleDroppedRequests},
                              {"budget", budget.channelRequestBudget}}},
                {"significance", {{"maxLiveInstances", budget.maxLiveInstances}, {"stopped", budget.evictedInstances}}}
            };
        }

        // ------------------------------------------------------------------
        // Audio
        // ------------------------------------------------------------------

        // Why the voice list is empty; "" when it is not.
        std::string audioNote(const AudioState& state)
        {
            if (!state.capture.available)
            {
                return "No audio device is open: nothing can play.";
            }
            if (!state.capture.editorWindow && !state.capture.agent)
            {
                return "Voice capture is off, so the list is empty. Call audio_debug_set {voiceDebug:true}, then read "
                       "again.";
            }
            if (!state.voices.empty())
            {
                return {};
            }
            if (state.counts.realVoices + state.counts.virtualVoices > 0)
            {
                return "Capture has just started; rows are published about every 0.1 s. Read again.";
            }
            return state.playMode ? "Nothing is playing."
                                  : "Nothing is playing. Sounds play in Play mode (play_start) or when auditioned in "
                                    "the editor.";
        }

        json voiceJson(const types::AudioVoiceRow& voice, const std::optional<std::filesystem::path>& root)
        {
            // 2D and streaming voices play at the listener, so a place would be a made-up number.
            const bool placed = voice.kind != types::AudioVoiceKind::Sound2D &&
                voice.kind != types::AudioVoiceKind::Stream;
            return {
                {"handle", std::to_string(voice.handle)}, // streams use bit 63: not a safe JSON integer
                {"path", assetJson(root, voice.path)},
                {"bus", voice.busName},
                {"kind", types::audioVoiceKindToString(voice.kind)},
                {"level", env::floatJson(voice.level)},
                {"levelDb", voice.level > 0.0f ? env::floatJson(20.0f * std::log10(voice.level)) : json(nullptr)},
                {"priority", voice.priority},
                {"priorityLabel", types::voicerows::priorityLabel(voice.priority)},
                {"playing", voice.playing},
                {"position", placed ? env::vec3Json(voice.position) : json(nullptr)},
                {"distance", placed ? env::floatJson(voice.distance) : json(nullptr)},
                {"time", env::floatJson(voice.playbackPosition)}
            };
        }

        // ------------------------------------------------------------------
        // Streaming
        // ------------------------------------------------------------------

        int64_t distanceSquared(const world::SectorCoord& a, const world::SectorCoord& b)
        {
            const int64_t dx = static_cast<int64_t>(a.x) - b.x;
            const int64_t dz = static_cast<int64_t>(a.z) - b.z;
            return dx * dx + dz * dz;
        }

        json sourceJson(const events::world::StreamingOverlaySource& source)
        {
            return {
                {"camera", source.isCamera},
                {"position", env::vec3Json(source.position)},
                {"radiusMultiplier", env::floatJson(source.radiusMultiplier)},
                {"priority", source.priority},
                {"target", targetStateName(source.targetState)}
            };
        }

        json memoryJson(const events::world::SectorPrefetchStats& memory)
        {
            return {
                {"loadedSectors", {{"count", memory.loadedSectors}, {"cap", capJson(memory.loadedSectorCap)},
                                   {"evictions", memory.loadedSectorEvictions}}},
                {"prefetch", {{"sectors", memory.prefetchedSectors}, {"reading", memory.prefetchingSectors},
                              {"bytes", memory.bytes}, {"reservedBytes", memory.prefetchPoolBytes},
                              {"cap", capJson(memory.prefetchPoolCap)}, {"evictions", memory.prefetchEvictions}}},
                {"hlod", {{"bytes", memory.hlodProxyBytes}, {"cap", capJson(memory.hlodProxyCap)},
                          {"evictions", memory.hlodEvictions}}}
            };
        }

        // ------------------------------------------------------------------
        // Navigation
        // ------------------------------------------------------------------

        json agentJson(const events::navmesh::CrowdAgentRow& agent, const EntityName& nameOf)
        {
            return {
                {"entity", entityId(agent.entity)},
                {"name", nameOf(agent.entity)},
                {"position", env::vec3Json(agent.position)},
                {"velocity", env::vec3Json(agent.velocity)},
                {"speed", env::floatJson(glm::length(agent.velocity))},
                {"maxSpeed", env::floatJson(agent.maxSpeed)},
                {"target", agent.target.has_value() ? env::vec3Json(*agent.target) : json(nullptr)},
                {"distanceToTarget", agent.target.has_value()
                                         ? env::floatJson(glm::distance(agent.position, *agent.target))
                                         : json(nullptr)},
                {"stuckSeconds", env::floatJson(agent.stuckSeconds)},
                {"group", agent.groupId != 0 ? json(agent.groupId) : json(nullptr)}
            };
        }

        json groupJson(const events::navmesh::GroupMoveRow& group, bool details, std::size_t max,
                       const EntityName& nameOf)
        {
            json corridor{{"waypoints", group.corridor.size()},
                          {"length", env::floatJson(navtool::pathLength(group.corridor))}};
            json out{
                {"id", group.id},
                {"destination", env::vec3Json(group.destination)},
                {"formation", formationName(group.formation)},
                {"members", group.members.size()},
                {"arrived", std::count_if(group.members.begin(), group.members.end(),
                                          [](const events::navmesh::GroupMemberRow& member) { return member.arrived; })}
            };
            if (details)
            {
                corridor["points"] = listJson(group.corridor, max, [](const glm::vec3& point)
                {
                    return env::vec3Json(point);
                });
                out["memberList"] = listJson(group.members, max, [&nameOf](const events::navmesh::GroupMemberRow& member)
                {
                    return json{{"entity", entityId(member.entity)}, {"name", nameOf(member.entity)},
                                {"arrived", member.arrived}};
                });
            }
            out["corridor"] = std::move(corridor);
            return out;
        }
    }

    nlohmann::json vfxJson(VfxState state, std::size_t max, const std::optional<std::filesystem::path>& root)
    {
        std::sort(state.instances.begin(), state.instances.end(),
                  [](const services::VFXInstanceRow& a, const services::VFXInstanceRow& b)
                  {
                      return a.particleCount != b.particleCount ? a.particleCount > b.particleCount : a.id < b.id;
                  });
        std::sort(state.warnings.begin(), state.warnings.end(),
                  [](const auto& a, const auto& b) { return a.lastSeq > b.lastSeq; });

        json out{
            {"playMode", state.playMode},
            {"budget", vfxBudgetJson(state.budget, state.cull)},
            {"qualityTier", qualityTierName(state.qualityTier)},
            {"combos", {{"active", state.combos.activeCombos}, {"playing", state.combos.playingCombos},
                        {"childInstances", state.combos.liveChildInstances},
                        {"culledSpawns", state.combos.culledSpawns}, {"pooledReuses", state.combos.pooledReuses}}},
            {"instances", listJson(state.instances, max, [&root](const services::VFXInstanceRow& row)
            {
                return json{
                    {"id", row.id},
                    {"asset", assetJson(root, row.assetPath)},
                    {"entity", row.entityId != 0 ? json(row.entityId) : json(nullptr)},
                    {"position", env::vec3Json(row.worldPosition)},
                    {"particles", row.particleCount},
                    {"active", row.active},
                    {"stopped", row.significanceEvicted},
                    {"inFrustum", row.inFrustum},
                    {"lod", row.lod},
                    {"priority", priorityName(row.priority)},
                    {"loop", row.loop},
                    {"persistent", row.persistent}
                };
            })},
            {"warnings", listJson(state.warnings, max,
                                  [](const services::events::vfxruntime::VFXWarningInfo& warning)
            {
                return json{{"source", warning.source}, {"message", warning.message}, {"count", warning.count}};
            })}
        };
        if (!state.playMode && state.instances.empty())
        {
            addNote(out, "No effect is live. In Edit mode only previews run (vfx_play); the per-tick counters are those "
                         "of the last tick.");
        }
        return out;
    }

    nlohmann::json animationJson(bool playMode, const services::events::animation::AnimationBudgetStatsResult& stats,
                                 const services::events::animation::AnimationLODConfigResult& lod)
    {
        json out{{"playMode", playMode}, {"animators", stats.totalAnimators}};
        if (!playMode)
        {
            out["lastFrame"] = nullptr;
            addNote(out, "No animator runs in Edit mode (animation_preview is separate).");
            return out;
        }

        const float fromDistance[4] = {0.0f, lod.lod0Distance, lod.lod1Distance, lod.lod2Distance};
        const uint32_t interval[4] = {lod.lod0Interval, lod.lod1Interval, lod.lod2Interval, 0};
        int64_t onScreen = 0;
        json levels = json::array();
        for (int level = 0; level < 4; ++level)
        {
            onScreen += stats.lodCounts[level];
            levels.push_back(json{{"level", level},
                                  {"animators", stats.lodCounts[level]},
                                  {"fromDistance", env::floatJson(fromDistance[level])},
                                  {"poseEveryFrames", interval[level] != 0 ? json(interval[level]) : json(nullptr)}});
        }
        // An animator removed since that frame makes the difference negative.
        const int64_t idle =
            static_cast<int64_t>(stats.totalAnimators) - static_cast<int64_t>(stats.culledEntities) - onScreen;
        out["lastFrame"] = {{"onScreen", onScreen}, {"offScreen", stats.culledEntities},
                            {"idle", std::max<int64_t>(idle, 0)}, {"lod", std::move(levels)}};
        return out;
    }

    nlohmann::json captureJson(const events::audio::VoiceCaptureState& capture)
    {
        return {{"on", capture.editorWindow || capture.agent}, {"editorWindow", capture.editorWindow},
                {"agent", capture.agent}};
    }

    nlohmann::json audioJson(AudioState state, std::size_t max, const std::optional<std::filesystem::path>& root)
    {
        types::voicerows::sortRows(state.voices, types::voicerows::Column::Level, false);

        // Both come from the captured rows: without a capture they are unknown, not zero.
        json streams = nullptr;
        json byBus = nullptr;
        if (state.capture.editorWindow || state.capture.agent)
        {
            streams = types::voicerows::countKind(state.voices, types::AudioVoiceKind::Stream);
            byBus = json::array();
            for (const types::voicerows::BusCount& bus : types::voicerows::countByBus(state.voices))
            {
                byBus.push_back(json{{"bus", bus.busName}, {"voices", bus.voices}});
            }
        }

        json out{
            {"available", state.capture.available},
            {"playMode", state.playMode},
            {"counts", {{"real", state.counts.realVoices},
                        {"maxReal", state.counts.maxRealVoices > 0 ? json(state.counts.maxRealVoices) : json(nullptr)},
                        {"virtual", state.counts.virtualVoices}}},
            {"capture", captureJson(state.capture)},
            {"streams", std::move(streams)},
            {"byBus", std::move(byBus)},
            {"voices", listJson(state.voices, max, [&root](const types::AudioVoiceRow& voice)
            {
                return voiceJson(voice, root);
            })}
        };
        addNote(out, audioNote(state));
        return out;
    }

    nlohmann::json renderTexturesJson(RenderTextureState state, std::size_t max)
    {
        std::sort(state.textures.begin(), state.textures.end(),
                  [](const services::RenderTextureDebugInfo& a, const services::RenderTextureDebugInfo& b)
                  {
                      return a.priority != b.priority ? a.priority < b.priority : a.textureId < b.textureId;
                  });

        const int everyFrame = services::rttdebug::countEveryFrame(state.textures);
        json out{
            {"playMode", state.playMode},
            {"everyFrame", {{"active", everyFrame}, {"advisedMax", services::rttdebug::everyFrameSoftBudget}}},
            {"textures", listJson(state.textures, max, [&state](const services::RenderTextureDebugInfo& texture)
            {
                const auto owner = state.owners.find(texture.textureId);
                const bool owned = owner != state.owners.end();
                return json{
                    {"id", texture.textureId},
                    {"entity", owned ? entityId(owner->second.entity) : json(nullptr)},
                    {"name", owned ? json(owner->second.name) : json(nullptr)},
                    {"width", texture.width},
                    {"height", texture.height},
                    {"updateMode", updateModeName(texture.updateMode)},
                    {"priority", texture.priority},
                    {"enabled", texture.enabled},
                    {"drawn", texture.drawn},
                    {"state", services::rttdebug::stateName(texture)}
                };
            })}
        };
        if (!state.playMode && state.textures.empty())
        {
            addNote(out, "Cameras and scripts create render textures in Play mode (play_start).");
        }
        else if (everyFrame > services::rttdebug::everyFrameSoftBudget)
        {
            const std::string count = std::to_string(everyFrame);
            addNote(out, count + " EveryFrame render textures draw the whole scene " + count +
                             " more times; use OnDemand or FixedInterval.");
        }
        return out;
    }

    nlohmann::json streamingJson(StreamingState state, int64_t grid, std::size_t max)
    {
        const events::world::StreamingOverlaySnapshot& summary = state.ring.summary;
        if (summary.gridIndex != grid)
        {
            throw std::runtime_error("Grid " + std::to_string(grid) + " does not exist: the world has " +
                                     std::to_string(summary.gridCount) + " grid(s), counted from 0");
        }

        uint32_t states[6] = {}; // by SectorState
        uint32_t dirty = 0;
        uint32_t hlodCovered = 0;
        std::vector<events::world::StreamingOverlayCell> sectors;
        for (const events::world::StreamingOverlayCell& cell : state.ring.cells)
        {
            if (cell.exists)
            {
                ++states[static_cast<std::size_t>(cell.state)];
                dirty += cell.dirty ? 1 : 0;
            }
            hlodCovered += cell.hlodVisible ? 1 : 0;
            if (cell.exists || cell.hlodVisible)
            {
                sectors.push_back(cell);
            }
        }
        json stateCounts = json::object();
        for (std::size_t i = 0; i < std::size(states); ++i)
        {
            stateCounts[sectorStateName(static_cast<world::SectorState>(i))] = states[i];
        }

        const world::SectorCoord center = summary.center;
        std::sort(sectors.begin(), sectors.end(),
                  [center](const events::world::StreamingOverlayCell& a, const events::world::StreamingOverlayCell& b)
                  {
                      return std::tuple(distanceSquared(a.coord, center), a.coord.z, a.coord.x) <
                          std::tuple(distanceSquared(b.coord, center), b.coord.z, b.coord.x);
                  });
        std::sort(state.ring.sources.begin(), state.ring.sources.end(),
                  [](const events::world::StreamingOverlaySource& a, const events::world::StreamingOverlaySource& b)
                  {
                      if (a.isCamera != b.isCamera)
                      {
                          return a.isCamera;
                      }
                      if (a.priority != b.priority)
                      {
                          return a.priority > b.priority;
                      }
                      return std::tie(a.position.x, a.position.z, a.position.y) <
                          std::tie(b.position.x, b.position.z, b.position.y);
                  });

        json out{
            {"worldMode", true},
            {"playMode", state.playMode},
            {"grid", {
                {"index", summary.gridIndex},
                {"count", summary.gridCount},
                {"name", summary.gridName},
                {"center", json::array({center.x, center.z})},
                {"sectorWorldSize", env::floatJson(summary.sectorWorldSize)},
                {"radii", {{"load", env::floatJson(summary.loadRadius)},
                           {"prefetch", env::floatJson(summary.prefetchRadius)},
                           {"unload", env::floatJson(summary.unloadRadius)}}},
                {"limits", {{"loadsPerFrame", state.config.maxLoadsPerFrame},
                            {"prefetchesPerFrame", state.config.maxPrefetchesPerFrame},
                            {"unloadsPerFrame", state.config.maxUnloadsPerFrame},
                            {"entitiesPerFrame", state.config.maxEntitiesPerFrame}}},
                {"overrideActive", summary.overrideActive},
                {"paused", summary.paused},
                {"burstFramesRemaining", summary.burstFramesRemaining}
            }},
            {"ring", {{"radius", summary.radius}, {"clamped", summary.radiusClamped},
                      {"states", std::move(stateCounts)}, {"dirty", dirty}, {"hlodCovered", hlodCovered}}},
            {"sources", listJson(state.ring.sources, max, sourceJson)},
            {"sectors", listJson(sectors, max, [center](const events::world::StreamingOverlayCell& cell)
            {
                const double distance = std::sqrt(static_cast<double>(distanceSquared(cell.coord, center)));
                return json{
                    {"x", cell.coord.x},
                    {"z", cell.coord.z},
                    {"state", cell.exists ? json(sectorStateName(cell.state)) : json(nullptr)},
                    {"dirty", cell.dirty},
                    {"distance", env::floatJson(static_cast<float>(distance))},
                    {"hlodTier", cell.hlodVisible ? json(cell.hlodTier) : json(nullptr)}
                };
            })},
            {"memory", memoryJson(state.memory)}
        };
        if (!state.playMode && !state.config.editModeStreaming)
        {
            addNote(out, "Edit mode does not stream this grid (editModeStreaming is off): the ring is centred on the "
                         "viewport camera, and sectors load by hand.");
        }
        return out;
    }

    nlohmann::json navigationJson(bool playMode, events::navmesh::NavigationDebugData data,
                                  std::optional<uint64_t> group, std::size_t max, const EntityName& nameOf)
    {
        json crowd{
            {"agents", data.agents.size()},
            {"moving", std::count_if(data.agents.begin(), data.agents.end(),
                                     [](const events::navmesh::CrowdAgentRow& agent) { return agent.target.has_value(); })},
            {"suspended", data.suspendedAgents},
            {"rebuilding", data.rebuildingCrowd},
            {"waiting", data.waitingDestinations}
        };

        if (group.has_value())
        {
            std::erase_if(data.groups, [&group](const events::navmesh::GroupMoveRow& row) { return row.id != *group; });
            if (data.groups.empty())
            {
                throw std::runtime_error("Group " + std::to_string(*group) +
                                         " is not moving: it arrived, its members got new orders, or it never existed");
            }
            std::erase_if(data.agents,
                          [&group](const events::navmesh::CrowdAgentRow& row) { return row.groupId != *group; });
        }

        std::sort(data.agents.begin(), data.agents.end(),
                  [](const events::navmesh::CrowdAgentRow& a, const events::navmesh::CrowdAgentRow& b)
                  {
                      if (a.stuckSeconds != b.stuckSeconds)
                      {
                          return a.stuckSeconds > b.stuckSeconds;
                      }
                      if (a.target.has_value() != b.target.has_value())
                      {
                          return a.target.has_value();
                      }
                      return a.entity < b.entity;
                  });
        std::sort(data.groups.begin(), data.groups.end(),
                  [](const events::navmesh::GroupMoveRow& a, const events::navmesh::GroupMoveRow& b) { return a.id > b.id; });

        json out{
            {"playMode", playMode},
            {"crowd", std::move(crowd)},
            {"agents", listJson(data.agents, max, [&nameOf](const events::navmesh::CrowdAgentRow& agent)
            {
                return agentJson(agent, nameOf);
            })},
            {"groups", listJson(data.groups, max, [&group, max, &nameOf](const events::navmesh::GroupMoveRow& row)
            {
                return groupJson(row, group.has_value(), max, nameOf);
            })}
        };
        if (data.rebuildingCrowd)
        {
            addNote(out, "A navmesh bake is replacing the crowd: no agent is in it until the bake ends "
                         "(navmesh_get_info, bake).");
        }
        else if (!playMode)
        {
            addNote(out, "Agents join the crowd in Play mode.");
        }
        return out;
    }
}
