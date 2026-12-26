#pragma once

#include "SettingsTable.hpp"
#include "../protocol/ArgReader.hpp"

#include "data/PipelineWarmupTypes.hpp"
#include "events/render/LightStreamingEvents.hpp"
#include "providers/render/IBillboardRenderProvider.hpp"
#include "providers/render/IOffScreenProvider.hpp"
#include "types/RenderSettings.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// VK-1816: the JSON of the render stats tools (RenderStatsTools.cpp). Pure functions of the engine's stats
// structs: nothing here dispatches, so every function runs on any thread. A value keeps its member name,
// except where that name hides the unit (the fragmentation of the light pools is a percent).
namespace mcp::tools::renderstats
{
    using LightStreamingConfig = ::render::lighting::LightStreamingConfig;
    using LightStreamingStats = ::render::lighting::LightStreamingStats;
    using ShadowStreamingStats = ::events::render::lightstreaming::ShadowStreamingStats;

    // The sections of stats_culling, in the order the tool documents them.
    const std::vector<std::string>& cullingSectionNames();

    // The 'sections' argument in its canonical spelling; every section when it is absent. ArgError for an
    // unknown name and for an empty array.
    std::vector<std::string> parseSections(const ArgReader& reader);

    bool wants(const std::vector<std::string>& sections, std::string_view name);

    // 'describes' plus the given sections. An input whose section is not asked for is not read.
    nlohmann::json cullingJson(const services::CullingDebugStats& stats, const services::TerrainDrawHealth& health,
                               const services::GPUPipelineStatus& pipeline, const std::vector<std::string>& sections);

    // One sentence about the sections that are present.
    std::string cullingSummary(const services::CullingDebugStats& stats, const services::TerrainDrawHealth& health,
                               const std::vector<std::string>& sections);

    // `shadowsOn` and `rtOn` are the scene's switches: the stats structs do not say that shadows are off. The
    // light list starts with the most pages and is cut after `maxLights`.
    nlohmann::json shadowsJson(const services::ShadowStats& shadow, const ShadowStreamingStats& streaming,
                               const types::RTShadowStats& rayTraced, bool shadowsOn, bool rtOn, std::size_t maxLights);

    nlohmann::json lightsJson(bool running, const LightStreamingStats& stats, const LightStreamingConfig& config);

    nlohmann::json miscJson(const services::BillboardRenderStats& billboards, const services::PipelineWarmupStats& warmup);

    // Every member of LightStreamingConfig; the ranges are the sliders of the Light Streaming window.
    const env::SectionTable<LightStreamingConfig>& lightStreamingTable();
}
