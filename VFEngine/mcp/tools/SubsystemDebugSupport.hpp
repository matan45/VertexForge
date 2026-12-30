#pragma once

#include "data/DTOs.hpp"
#include "data/EntityHandle.hpp"
#include "data/VFXTypes.hpp"
#include "events/animation/AnimationBudgetEvents.hpp"
#include "events/audio/VoiceCaptureEvents.hpp"
#include "events/navmesh/NavigationDebugEvents.hpp"
#include "events/vfx/VFXRuntimeEvents.hpp"
#include "events/vfx/VFXSequenceRuntimeEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "types/AudioTypes.hpp"
#include "vfx/VFXScalability.hpp"
#include "world/WorldTypes.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// VK-1818: the replies of the subsystem debug tools (SubsystemDebugTools.cpp). A tool reads the engine into one of
// the *State structs below; everything here is a pure function of it: nothing dispatches, any thread.
//
// Lists are sorted by what the question usually is (most particles, loudest, nearest, stuck longest) and always
// end in a unique tie-break, because the engine keeps most of them in unordered maps: two calls must agree. Counts
// are over the whole list, never over the returned part.
namespace mcp::tools::subsystemdebug
{
    // {total, returned, truncated, items}: the first `max` rows.
    template <typename Row, typename ToJson>
    nlohmann::json listJson(const std::vector<Row>& rows, std::size_t max, ToJson&& toJson)
    {
        const std::size_t returned = rows.size() < max ? rows.size() : max;
        nlohmann::json items = nlohmann::json::array();
        for (std::size_t i = 0; i < returned; ++i)
        {
            items.push_back(toJson(rows[i]));
        }
        return {{"total", rows.size()}, {"returned", returned}, {"truncated", returned < rows.size()},
                {"items", std::move(items)}};
    }

    // ------------------------------------------------------------------
    // vfx_debug_get
    // ------------------------------------------------------------------

    struct VfxState
    {
        bool playMode = false;
        services::events::vfxruntime::VFXBudgetStatsResult budget;
        services::events::vfxruntime::VFXCullStateResult cull;
        vfx::VFXQualityTier qualityTier = vfx::VFXQualityTier::High;
        services::events::vfxsequence::VFXComboStatsResult combos;
        std::vector<services::VFXInstanceRow> instances;
        std::vector<services::events::vfxruntime::VFXWarningInfo> warnings;
    };

    // Asset paths are reported relative to `root`.
    nlohmann::json vfxJson(VfxState state, std::size_t max, const std::optional<std::filesystem::path>& root);

    // ------------------------------------------------------------------
    // animation_debug_get
    // ------------------------------------------------------------------

    // The counts are those of the last Play frame, so lastFrame is null outside Play.
    nlohmann::json animationJson(bool playMode, const services::events::animation::AnimationBudgetStatsResult& stats,
                                 const services::events::animation::AnimationLODConfigResult& lod);

    // ------------------------------------------------------------------
    // audio_debug_get / audio_debug_set
    // ------------------------------------------------------------------

    struct AudioState
    {
        bool playMode = false;
        events::audio::VoiceCaptureState capture;
        types::AudioVoiceStats counts;
        std::vector<types::AudioVoiceRow> voices; // empty while nobody captures
    };

    // {on, editorWindow, agent}
    nlohmann::json captureJson(const events::audio::VoiceCaptureState& capture);

    nlohmann::json audioJson(AudioState state, std::size_t max, const std::optional<std::filesystem::path>& root);

    // ------------------------------------------------------------------
    // rtt_debug_get
    // ------------------------------------------------------------------

    struct RenderTextureOwner
    {
        services::EntityHandle entity;
        std::string name;
    };

    struct RenderTextureState
    {
        bool playMode = false;
        std::vector<services::RenderTextureDebugInfo> textures;
        std::unordered_map<uint32_t, RenderTextureOwner> owners; // by texture id
    };

    nlohmann::json renderTexturesJson(RenderTextureState state, std::size_t max);

    // ------------------------------------------------------------------
    // streaming_debug_get
    // ------------------------------------------------------------------

    struct StreamingState
    {
        bool playMode = false;
        events::world::StreamingRing ring;
        world::SectorStreamingConfig config; // the grid's effective one
        events::world::SectorPrefetchStats memory;
    };

    // std::runtime_error when the ring is not `grid`'s: the service answers for the primary grid when the world has
    // no such grid.
    nlohmann::json streamingJson(StreamingState state, int64_t grid, std::size_t max);

    // ------------------------------------------------------------------
    // navigation_debug_get
    // ------------------------------------------------------------------

    // The entity's name, or null when it no longer exists.
    using EntityName = std::function<nlohmann::json(const services::EntityHandle&)>;

    // With `group`: only that group and its members, with the lists corridor.points and memberList;
    // std::runtime_error when no such group is moving. `max` cuts every list, those two included.
    nlohmann::json navigationJson(bool playMode, events::navmesh::NavigationDebugData data,
                                  std::optional<uint64_t> group, std::size_t max, const EntityName& nameOf);
}
