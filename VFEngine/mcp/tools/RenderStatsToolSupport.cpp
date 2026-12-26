#include "RenderStatsToolSupport.hpp"

#include "stats/FrameDrawStats.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace mcp::tools::renderstats
{
    namespace
    {
        using env::floatJson;

        nlohmann::json camerasJson(const services::CullingDebugStats& stats)
        {
            nlohmann::json list = nlohmann::json::array();
            for (const services::CameraCullingStats& camera : stats.cameraStats)
            {
                list.push_back({
                    {"cameraId", camera.cameraId},
                    {"isActive", camera.isActive},
                    {"frustumReady", camera.frustumReady},
                    {"bvhBuilt", camera.bvhBuilt},
                    {"totalMeshEntities", camera.totalMeshEntities}
                });
            }
            return {{"activeCameraId", stats.activeCameraId}, {"list", std::move(list)}};
        }

        nlohmann::json bvhJson(const services::CullingDebugStats& stats)
        {
            return {
                {"staticBvhEntityCount", stats.staticBvhEntityCount},
                {"dynamicBvhEntityCount", stats.dynamicBvhEntityCount},
                {"staticBvhNodeCount", stats.staticBvhNodeCount},
                {"dynamicBvhNodeCount", stats.dynamicBvhNodeCount},
                {"staticLightBvhCount", stats.staticLightBvhCount},
                {"dynamicLightBvhCount", stats.dynamicLightBvhCount},
                {"staticLightBvhNodeCount", stats.staticLightBvhNodeCount},
                {"dynamicLightBvhNodeCount", stats.dynamicLightBvhNodeCount}
            };
        }

        nlohmann::json gpuDrivenJson(const services::GPUDrivenDebugStats& gpu)
        {
            return {
                {"enabled", gpu.enabled},
                {"frustumCullingEnabled", gpu.frustumCullingEnabled},
                {"occlusionCullingEnabled", gpu.occlusionCullingEnabled},
                {"lodSelectionEnabled", gpu.lodSelectionEnabled},
                {"hiZMipLevels", gpu.hiZMipLevels},
                {"totalObjects", gpu.totalObjects},
                {"totalInstances", gpu.totalInstances},
                {"visibleObjects", gpu.visibleObjects},
                {"culledByFrustum", gpu.culledByFrustum},
                {"culledByOcclusion", gpu.culledByOcclusion},
                {"culledByDistance", gpu.culledByDistance},
                {"objectsPerLod", nlohmann::json::array({gpu.objectsLOD0, gpu.objectsLOD1, gpu.objectsLOD2,
                                                         gpu.objectsLOD3})},
                {"mergedVertexCount", gpu.mergedVertexCount},
                {"mergedIndexCount", gpu.mergedIndexCount},
                {"registeredMeshCount", gpu.registeredMeshCount},
                {"registeredTextureCount", gpu.registeredTextureCount},
                {"batchCount", gpu.batchCount},
                {"commandsPerBatch", gpu.commandsPerBatch},
                {"totalCapacity", gpu.totalCapacity},
                {"drawCalls", gpu.drawCalls},
                {"drawCommandBufferSize", gpu.drawCommandBufferSize},
                {"drawCountBufferSize", gpu.drawCountBufferSize},
                {"perDrawDataBufferSize", gpu.perDrawDataBufferSize},
                {"totalMemoryUsage", gpu.totalMemoryUsage},
                {"meshletFrustumCullingEnabled", gpu.meshletFrustumCullingEnabled},
                {"meshletBackfaceCullingEnabled", gpu.meshletBackfaceCullingEnabled},
                {"meshletOcclusionCullingEnabled", gpu.meshletOcclusionCullingEnabled},
                {"totalMeshlets", gpu.totalMeshlets},
                {"meshletsCulledByFrustum", gpu.meshletsCulledByFrustum},
                {"meshletsCulledByBackface", gpu.meshletsCulledByBackface},
                {"meshletsCulledByOcclusion", gpu.meshletsCulledByOcclusion},
                {"visibleMeshlets", gpu.visibleMeshlets},
                {"bvhLightCullingEnabled", gpu.bvhLightCullingEnabled},
                {"hiZLightOcclusionEnabled", gpu.hiZLightOcclusionEnabled},
                {"totalLights", gpu.totalLights},
                {"lightsAfterBVHCull", gpu.lightsAfterBVHCull},
                {"lightsAfterHiZCull", gpu.lightsAfterHiZCull},
                {"lightsCulledByBVH", gpu.lightsCulledByBVH},
                {"lightsCulledByHiZ", gpu.lightsCulledByHiZ}
            };
        }

        nlohmann::json terrainJson(const services::TerrainDebugStats& terrain, const services::TerrainDrawHealth& health)
        {
            return {
                {"updateTerrainUs", floatJson(terrain.updateTerrainUs)},
                {"streamingUs", floatJson(terrain.streamingUs)},
                {"buildTileDataUs", floatJson(terrain.buildTileDataUs)},
                {"uploadTileDataUs", floatJson(terrain.uploadTileDataUs)},
                {"totalTiles", terrain.totalTiles},
                {"culledTiles", terrain.culledTiles},
                {"totalMeshlets", terrain.totalMeshlets},
                {"culledMeshlets", terrain.culledMeshlets},
                {"culledByOcclusion", terrain.culledByOcclusion},
                {"visibleMeshlets", terrain.visibleMeshlets},
                {"lodCounts", nlohmann::json::array({terrain.lodCount0, terrain.lodCount1, terrain.lodCount2,
                                                     terrain.lodCount3, terrain.lodCount4, terrain.lodCount5})},
                {"tilesLoaded", terrain.tilesLoaded},
                {"tilesStreaming", terrain.tilesStreaming},
                {"fallbackTiles", terrain.fallbackTiles},
                {"fullDetailTiles", terrain.fullDetailTiles},
                {"uploadsThisFrame", terrain.uploadsThisFrame},
                {"memoryUsedBytes", terrain.memoryUsedBytes},
                {"memoryBudgetBytes", terrain.memoryBudgetBytes},
                {"bytesUploadedThisFrame", terrain.bytesUploadedThisFrame},
                {"drawHealth", {
                    {"available", health.available},
                    {"mainViewHeartbeat", health.mainViewHeartbeat},
                    {"silentDispatches", health.silentDispatches},
                    {"silentDispatchLimit", health.silentDispatchLimit},
                    {"alarm", health.alarm}
                }}
            };
        }

        nlohmann::json waterJson(const services::WaterDebugStats& water)
        {
            return {
                {"readbackUs", floatJson(water.readbackUs)},
                {"dispatchUs", floatJson(water.dispatchUs)},
                {"updateUs", floatJson(water.updateUs)},
                {"renderUs", floatJson(water.renderUs)}
            };
        }

        nlohmann::json textureStreamingJson(const services::TextureStreamDebugStats& textures)
        {
            return {
                {"totalRegistered", textures.totalRegistered},
                {"fullyLoaded", textures.fullyLoaded},
                {"partiallyLoaded", textures.partiallyLoaded},
                {"pendingReads", textures.pendingReads},
                {"pendingUploads", textures.pendingUploads},
                {"uploadsThisFrame", textures.uploadsThisFrame},
                {"bytesUploadedThisFrame", textures.bytesUploadedThisFrame},
                {"vramUsedBytes", textures.vramUsedBytes},
                {"vramBudgetBytes", textures.vramBudgetBytes},
                {"evictionsThisFrame", textures.evictionsThisFrame}
            };
        }

        nlohmann::json drawCallsJson(const services::CullingDebugStats& stats)
        {
            nlohmann::json byCategory = nlohmann::json::array();
            for (std::size_t i = 0; i < stats.drawCallsByCategory.size(); ++i)
            {
                byCategory.push_back({
                    {"category", ::render::drawCategoryName(static_cast<::render::DrawCategory>(i))},
                    {"drawCalls", stats.drawCallsByCategory[i]}
                });
            }
            return {{"total", stats.totalDrawCalls}, {"byCategory", std::move(byCategory)}};
        }

        nlohmann::json gpuPipelineJson(const services::GPUPipelineStatus& pipeline)
        {
            return {
                {"asyncComputeEnabled", pipeline.asyncComputeEnabled},
                {"parallelShadowRecording", pipeline.parallelShadowRecording},
                {"parallelSceneRecording", pipeline.parallelSceneRecording},
                {"asyncComputeQueueFamily", pipeline.asyncComputeQueueFamily},
                {"shadowRecordingUs", floatJson(pipeline.shadowRecordingUs)},
                {"shadowTileCount", pipeline.shadowTileCount},
                {"shadowThreadsUsed", pipeline.shadowThreadsUsed},
                {"sceneRecordingUs", floatJson(pipeline.sceneRecordingUs)},
                {"sceneSecondaryCount", pipeline.sceneSecondaryCount},
                {"workerThreadCount", pipeline.workerThreadCount}
            };
        }

        const char* shadowLightTypeName(uint32_t type)
        {
            switch (type)
            {
            case 0: return "Directional";
            case 1: return "Spot";
            case 2: return "Point";
            default: return "Unknown";
            }
        }

        nlohmann::json rayTracedJson(const types::RTShadowStats& stats, bool enabled)
        {
            return {
                {"enabled", enabled},
                {"rayDispatchMs", floatJson(stats.rayDispatchMs)},
                {"denoiserMs", floatJson(stats.denoiserMs)},
                {"totalRTShadowMs", floatJson(stats.totalRTShadowMs)},
                {"blasBuildMs", floatJson(stats.blasBuildMs)},
                {"tlasBuildMs", floatJson(stats.tlasBuildMs)},
                {"blasTotalBytes", stats.blasTotalBytes},
                {"tlasTotalBytes", stats.tlasTotalBytes},
                {"scratchPeakBytes", stats.scratchPeakBytes},
                {"blasCount", stats.blasCount},
                {"tlasInstanceCount", stats.tlasInstanceCount},
                {"asMemoryOverBudget", stats.asMemoryOverBudget},
                {"budgetMs", floatJson(stats.budgetMs)},
                {"currentMaxRayDistance", floatJson(stats.currentMaxRayDistance)},
                {"currentSpatialPasses", stats.currentSpatialPasses},
                {"isThrottled", stats.isThrottled},
                {"framesOverBudget", stats.framesOverBudget},
                {"framesUnderBudget", stats.framesUnderBudget}
            };
        }
    }

    const std::vector<std::string>& cullingSectionNames()
    {
        static const std::vector<std::string> names{"cameras", "bvh", "gpuDriven", "terrain", "water",
                                                    "textureStreaming", "drawCalls", "gpuPipeline"};
        return names;
    }

    std::vector<std::string> parseSections(const ArgReader& reader)
    {
        const std::vector<std::string>& valid = cullingSectionNames();
        if (!reader.has("sections"))
        {
            return valid;
        }
        const std::vector<std::string> asked = reader.requireStringArray("sections");
        if (asked.empty())
        {
            throw ArgError("argument 'sections' must name at least one section (omit it for all of them): " +
                           env::detail::joined(valid));
        }
        std::vector<std::string> sections;
        for (const std::string& name : asked)
        {
            const auto found = std::find_if(valid.begin(), valid.end(), [&name](const std::string& candidate)
            {
                return env::detail::equalsIgnoreCase(candidate, name);
            });
            if (found == valid.end())
            {
                throw ArgError("unknown section '" + name + "'; valid sections: " + env::detail::joined(valid));
            }
            sections.push_back(*found);
        }
        return sections;
    }

    bool wants(const std::vector<std::string>& sections, std::string_view name)
    {
        return std::find(sections.begin(), sections.end(), name) != sections.end();
    }

    nlohmann::json cullingJson(const services::CullingDebugStats& stats, const services::TerrainDrawHealth& health,
                               const services::GPUPipelineStatus& pipeline, const std::vector<std::string>& sections)
    {
        nlohmann::json out{
            {"describes", {
                {"gpuCounters", "newest completed main-view frame (about two frames old)"},
                {"drawCalls", "last fully counted frame, every view"},
                {"cpuValues", "latest prepared frame"}
            }}
        };
        if (wants(sections, "cameras"))
        {
            out["cameras"] = camerasJson(stats);
        }
        if (wants(sections, "bvh"))
        {
            out["bvh"] = bvhJson(stats);
        }
        if (wants(sections, "gpuDriven"))
        {
            out["gpuDriven"] = gpuDrivenJson(stats.gpuDriven);
        }
        if (wants(sections, "terrain"))
        {
            out["terrain"] = terrainJson(stats.terrain, health);
        }
        if (wants(sections, "water"))
        {
            out["water"] = waterJson(stats.water);
        }
        if (wants(sections, "textureStreaming"))
        {
            out["textureStreaming"] = textureStreamingJson(stats.textureStream);
        }
        if (wants(sections, "drawCalls"))
        {
            out["drawCalls"] = drawCallsJson(stats);
        }
        if (wants(sections, "gpuPipeline"))
        {
            out["gpuPipeline"] = gpuPipelineJson(pipeline);
        }
        return out;
    }

    std::string cullingSummary(const services::CullingDebugStats& stats, const services::TerrainDrawHealth& health,
                               const std::vector<std::string>& sections)
    {
        std::vector<std::string> parts;
        if (wants(sections, "drawCalls"))
        {
            parts.push_back(std::to_string(stats.totalDrawCalls) + " draw calls");
        }
        if (wants(sections, "gpuDriven"))
        {
            parts.push_back(std::to_string(stats.gpuDriven.visibleObjects) + " of " +
                            std::to_string(stats.gpuDriven.totalObjects) + " objects visible");
        }
        if (wants(sections, "terrain"))
        {
            const uint32_t total = stats.terrain.totalTiles;
            const uint32_t visible = total - std::min(total, stats.terrain.culledTiles);
            parts.push_back("terrain " + std::to_string(visible) + " of " + std::to_string(total) + " tiles");
            if (health.alarm)
            {
                parts.push_back("terrain draw alarm raised");
            }
        }
        // These sections are zeros while the GPU-driven renderer does not exist.
        const bool fromGpuDriven = wants(sections, "gpuDriven") || wants(sections, "terrain") ||
                                   wants(sections, "water") || wants(sections, "textureStreaming");
        if (fromGpuDriven && !stats.gpuDriven.enabled)
        {
            parts.push_back("GPU-driven renderer inactive");
        }
        if (parts.empty())
        {
            return "Read " + env::detail::joined(sections) + ".";
        }
        std::string text;
        for (const std::string& part : parts)
        {
            text += text.empty() ? part : "; " + part;
        }
        return text + ".";
    }

    nlohmann::json shadowsJson(const services::ShadowStats& shadow, const ShadowStreamingStats& streaming,
                               const types::RTShadowStats& rayTraced, bool shadowsOn, bool rtOn, std::size_t maxLights)
    {
        std::vector<services::PerLightShadowInfo> lights = shadow.perLightInfo;
        std::sort(lights.begin(), lights.end(),
                  [](const services::PerLightShadowInfo& a, const services::PerLightShadowInfo& b)
                  {
                      return a.pagesAllocated != b.pagesAllocated ? a.pagesAllocated > b.pagesAllocated
                                                                  : a.entityId < b.entityId;
                  });
        const std::size_t total = lights.size();
        lights.resize(std::min(total, maxLights));

        nlohmann::json perLight = nlohmann::json::array();
        for (const services::PerLightShadowInfo& light : lights)
        {
            perLight.push_back({
                {"entityId", light.entityId},
                {"type", shadowLightTypeName(light.type)},
                {"pagesAllocated", light.pagesAllocated},
                {"pagesDirty", light.pagesDirty},
                {"pagesCached", light.pagesCached}
            });
        }

        nlohmann::json warnings = nlohmann::json::array();
        if (!shadowsOn)
        {
            warnings.push_back("Shadows are off in this scene's settings: pool, casters, cache and perLight may still "
                               "hold the values of the last frame that had shadows. Turn them on with "
                               "render_settings_set.");
        }

        return {
            {"enabled", shadowsOn},
            {"pool", {
                {"atlasWidth", shadow.atlasWidth},
                {"atlasHeight", shadow.atlasHeight},
                {"atlasUtilization", floatJson(shadow.atlasUtilization)}
            }},
            {"casters", {
                {"activeShadowCasters", shadow.activeShadowCasters},
                {"activeShadowViews", shadow.activeShadowViews},
                {"pointLightCount", shadow.pointLightCount},
                {"spotLightCount", shadow.spotLightCount},
                {"pointResolution", shadow.pointResolution}
            }},
            {"cache", {
                {"totalStaticLights", shadow.totalStaticLights},
                {"renderedThisFrame", shadow.renderedThisFrame},
                {"totalPages", shadow.totalPages},
                {"renderedPages", shadow.renderedPages},
                {"cachedPages", shadow.cachedPages},
                {"staticPagesRendered", shadow.staticPagesRendered},
                {"dynamicPagesRendered", shadow.dynamicPagesRendered},
                {"tileCopiesThisFrame", shadow.tileCopiesThisFrame},
                {"dynamicTilesAllocated", shadow.dynamicTilesAllocated}
            }},
            {"streaming", {
                {"pagesAllocatedThisFrame", streaming.pagesAllocatedThisFrame},
                {"pagesEvictedThisFrame", streaming.pagesEvictedThisFrame},
                {"pendingPages", streaming.pendingPages},
                {"poolUtilization", floatJson(streaming.poolUtilization)}
            }},
            {"perLight", std::move(perLight)},
            {"perLightTotal", total},
            {"perLightTruncated", total > maxLights},
            {"rayTraced", rayTracedJson(rayTraced, rtOn)},
            {"warnings", std::move(warnings)}
        };
    }

    nlohmann::json lightsJson(bool running, const LightStreamingStats& stats, const LightStreamingConfig& config)
    {
        nlohmann::json warnings = nlohmann::json::array();
        if (!running)
        {
            warnings.push_back("Light streaming is not running in this editor: the counts are 0 and the config shown "
                               "is the default one. lights_streaming_set refuses until it runs.");
        }
        return {
            {"running", running},
            {"stats", {
                {"registeredPointLights", stats.registeredPointLights},
                {"registeredSpotLights", stats.registeredSpotLights},
                {"activePointLights", stats.activePointLights},
                {"activeSpotLights", stats.activeSpotLights},
                {"excludedByBudget", stats.excludedByBudget},
                {"pointPoolUtilization", floatJson(stats.pointPoolUtilization)},
                {"spotPoolUtilization", floatJson(stats.spotPoolUtilization)},
                {"pointFragmentationPercent", floatJson(stats.pointFragmentation)},
                {"spotFragmentationPercent", floatJson(stats.spotFragmentation)}
            }},
            {"config", env::toJson(lightStreamingTable(), config)},
            {"warnings", std::move(warnings)}
        };
    }

    nlohmann::json miscJson(const services::BillboardRenderStats& billboards, const services::PipelineWarmupStats& warmup)
    {
        // culledByFrustum / culledByDistance are left out: nothing in the engine counts them, and a 0 would read
        // as "nothing was culled".
        return {
            {"billboards", {
                {"renderingEnabled", billboards.renderingEnabled},
                {"totalInstances", billboards.totalInstances},
                {"visibleInstances", billboards.visibleInstances}
            }},
            {"pipelineWarmup", {
                {"total", warmup.total},
                {"completed", warmup.completed},
                {"active", warmup.active}
            }}
        };
    }

    const env::SectionTable<LightStreamingConfig>& lightStreamingTable()
    {
        using C = LightStreamingConfig;
        static const env::SectionTable<C> table{
            .name = "light streaming",
            .fields = {
                env::uintField<C, &C::maxPointLights>("maxPointLights", 64, 4096,
                                                      "Point lights that may be active at once."),
                env::uintField<C, &C::maxSpotLights>("maxSpotLights", 32, 2048, "Spot lights that may be active at once."),
                env::floatField<C, &C::distanceWeight>("distanceWeight", 0.0, 5.0,
                                                       "Priority weight of being close to the camera."),
                env::floatField<C, &C::intensityWeight>("intensityWeight", 0.0, 5.0,
                                                        "Priority weight of the light's intensity."),
                env::floatField<C, &C::radiusWeight>("radiusWeight", 0.0, 5.0, "Priority weight of the light's radius."),
                env::floatField<C, &C::shadowWeight>("shadowWeight", 0.0, 10.0,
                                                     "Priority bonus of a light that casts shadows."),
                env::floatField<C, &C::staticBonus>("staticBonus", 0.0, 2.0, "Priority bonus of a static light."),
                env::floatField<C, &C::staticHysteresisMultiplier>("staticHysteresisMultiplier", 1.0, 5.0,
                                                                   "Factor on hysteresisMargin for static lights."),
                env::floatField<C, &C::hysteresisMargin>(
                    "hysteresisMargin", 0.0, 0.5,
                    "An active light stays active while its priority is within this margin below the cutoff.")
            }
        };
        return table;
    }
}
