#include <doctest.h>

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/RenderStatsToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/render/BillboardEvents.hpp"
#include "events/render/LightStreamingEvents.hpp"
#include "events/render/PipelineWarmupEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "impl/render/LightStreamingServiceImpl.hpp"
#include "providers/render/ILightStreamingProvider.hpp"
#include "stats/FrameDrawStats.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <utility>
#include <vector>

// VK-1816: the MCP render stats tools against a fake engine that answers their queries with chosen values and
// records which queries and commands were sent. The last test runs the real light streaming service, whose
// shadow-streaming query used to have no handler.
namespace
{
    namespace env = mcp::tools::env;
    namespace renderstats = mcp::tools::renderstats;
    namespace lightstreaming = events::render::lightstreaming;
    using nlohmann::json;

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    // ------------------------------------------------------------------
    // A stats struct whose members hold distinct values, so that two swapped keys fail.
    // ------------------------------------------------------------------

    template <typename T, typename M>
    using Members = std::vector<std::pair<const char*, M T::*>>;

    // Member i holds base + i.
    template <typename T, typename M>
    void number(T& target, const Members<T, M>& members, double base)
    {
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            target.*members[i].second = static_cast<M>(base + static_cast<double>(i));
        }
    }

    template <typename T, typename M>
    void checkNumbers(const json& section, const Members<T, M>& members, double base)
    {
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            const std::string key = members[i].first;
            INFO(key);
            REQUIRE(section.contains(key));
            REQUIRE(section.at(key).is_number());
            CHECK(section.at(key).get<double>() == base + static_cast<double>(i));
        }
    }

    // With one flag set at a time, exactly its own key is true.
    template <typename T, typename ToSection>
    void checkFlags(const Members<T, bool>& flags, ToSection toSection)
    {
        for (const auto& [setKey, setMember] : flags)
        {
            T value{};
            for (const auto& flag : flags)
            {
                value.*flag.second = false;
            }
            value.*setMember = true;
            const json section = toSection(value);
            for (const auto& flag : flags)
            {
                const std::string key = flag.first;
                INFO("set " << std::string(setKey) << ", read " << key);
                REQUIRE(section.contains(key));
                CHECK(section.at(key) == json(key == setKey));
            }
        }
    }

    using Culling = services::CullingDebugStats;
    using Gpu = services::GPUDrivenDebugStats;
    using Terrain = services::TerrainDebugStats;
    using Water = services::WaterDebugStats;
    using Textures = services::TextureStreamDebugStats;
    using Pipeline = services::GPUPipelineStatus;
    using Shadow = services::ShadowStats;
    using RayTraced = types::RTShadowStats;
    using Config = render::lighting::LightStreamingConfig;

    const Members<Culling, std::size_t> bvhCounts{
        {"staticBvhEntityCount", &Culling::staticBvhEntityCount},
        {"dynamicBvhEntityCount", &Culling::dynamicBvhEntityCount},
        {"staticBvhNodeCount", &Culling::staticBvhNodeCount},
        {"dynamicBvhNodeCount", &Culling::dynamicBvhNodeCount},
        {"staticLightBvhCount", &Culling::staticLightBvhCount},
        {"dynamicLightBvhCount", &Culling::dynamicLightBvhCount},
        {"staticLightBvhNodeCount", &Culling::staticLightBvhNodeCount},
        {"dynamicLightBvhNodeCount", &Culling::dynamicLightBvhNodeCount}};

    const Members<Gpu, bool> gpuFlags{
        {"enabled", &Gpu::enabled},
        {"frustumCullingEnabled", &Gpu::frustumCullingEnabled},
        {"occlusionCullingEnabled", &Gpu::occlusionCullingEnabled},
        {"lodSelectionEnabled", &Gpu::lodSelectionEnabled},
        {"meshletFrustumCullingEnabled", &Gpu::meshletFrustumCullingEnabled},
        {"meshletBackfaceCullingEnabled", &Gpu::meshletBackfaceCullingEnabled},
        {"meshletOcclusionCullingEnabled", &Gpu::meshletOcclusionCullingEnabled},
        {"bvhLightCullingEnabled", &Gpu::bvhLightCullingEnabled},
        {"hiZLightOcclusionEnabled", &Gpu::hiZLightOcclusionEnabled}};

    const Members<Gpu, uint32_t> gpuCounts{
        {"hiZMipLevels", &Gpu::hiZMipLevels},
        {"totalObjects", &Gpu::totalObjects},
        {"totalInstances", &Gpu::totalInstances},
        {"visibleObjects", &Gpu::visibleObjects},
        {"culledByFrustum", &Gpu::culledByFrustum},
        {"culledByOcclusion", &Gpu::culledByOcclusion},
        {"culledByDistance", &Gpu::culledByDistance},
        {"mergedVertexCount", &Gpu::mergedVertexCount},
        {"mergedIndexCount", &Gpu::mergedIndexCount},
        {"registeredMeshCount", &Gpu::registeredMeshCount},
        {"registeredTextureCount", &Gpu::registeredTextureCount},
        {"batchCount", &Gpu::batchCount},
        {"commandsPerBatch", &Gpu::commandsPerBatch},
        {"totalCapacity", &Gpu::totalCapacity},
        {"drawCalls", &Gpu::drawCalls},
        {"totalMeshlets", &Gpu::totalMeshlets},
        {"meshletsCulledByFrustum", &Gpu::meshletsCulledByFrustum},
        {"meshletsCulledByBackface", &Gpu::meshletsCulledByBackface},
        {"meshletsCulledByOcclusion", &Gpu::meshletsCulledByOcclusion},
        {"visibleMeshlets", &Gpu::visibleMeshlets},
        {"totalLights", &Gpu::totalLights},
        {"lightsAfterBVHCull", &Gpu::lightsAfterBVHCull},
        {"lightsAfterHiZCull", &Gpu::lightsAfterHiZCull},
        {"lightsCulledByBVH", &Gpu::lightsCulledByBVH},
        {"lightsCulledByHiZ", &Gpu::lightsCulledByHiZ}};

    const Members<Gpu, uint64_t> gpuSizes{
        {"drawCommandBufferSize", &Gpu::drawCommandBufferSize},
        {"drawCountBufferSize", &Gpu::drawCountBufferSize},
        {"perDrawDataBufferSize", &Gpu::perDrawDataBufferSize},
        {"totalMemoryUsage", &Gpu::totalMemoryUsage}};

    const Members<Terrain, float> terrainTimes{
        {"updateTerrainUs", &Terrain::updateTerrainUs},
        {"streamingUs", &Terrain::streamingUs},
        {"buildTileDataUs", &Terrain::buildTileDataUs},
        {"uploadTileDataUs", &Terrain::uploadTileDataUs}};

    const Members<Terrain, uint32_t> terrainCounts{
        {"totalTiles", &Terrain::totalTiles},
        {"culledTiles", &Terrain::culledTiles},
        {"totalMeshlets", &Terrain::totalMeshlets},
        {"culledMeshlets", &Terrain::culledMeshlets},
        {"culledByOcclusion", &Terrain::culledByOcclusion},
        {"visibleMeshlets", &Terrain::visibleMeshlets},
        {"tilesLoaded", &Terrain::tilesLoaded},
        {"tilesStreaming", &Terrain::tilesStreaming},
        {"fallbackTiles", &Terrain::fallbackTiles},
        {"fullDetailTiles", &Terrain::fullDetailTiles},
        {"uploadsThisFrame", &Terrain::uploadsThisFrame}};

    const Members<Terrain, std::size_t> terrainSizes{
        {"memoryUsedBytes", &Terrain::memoryUsedBytes},
        {"memoryBudgetBytes", &Terrain::memoryBudgetBytes},
        {"bytesUploadedThisFrame", &Terrain::bytesUploadedThisFrame}};

    const Members<Water, float> waterTimes{
        {"readbackUs", &Water::readbackUs},
        {"dispatchUs", &Water::dispatchUs},
        {"updateUs", &Water::updateUs},
        {"renderUs", &Water::renderUs}};

    const Members<Textures, uint32_t> textureCounts{
        {"totalRegistered", &Textures::totalRegistered},
        {"fullyLoaded", &Textures::fullyLoaded},
        {"partiallyLoaded", &Textures::partiallyLoaded},
        {"pendingReads", &Textures::pendingReads},
        {"pendingUploads", &Textures::pendingUploads},
        {"uploadsThisFrame", &Textures::uploadsThisFrame},
        {"evictionsThisFrame", &Textures::evictionsThisFrame}};

    const Members<Textures, std::size_t> textureSizes{
        {"bytesUploadedThisFrame", &Textures::bytesUploadedThisFrame},
        {"vramUsedBytes", &Textures::vramUsedBytes},
        {"vramBudgetBytes", &Textures::vramBudgetBytes}};

    const Members<Pipeline, bool> pipelineFlags{
        {"asyncComputeEnabled", &Pipeline::asyncComputeEnabled},
        {"parallelShadowRecording", &Pipeline::parallelShadowRecording},
        {"parallelSceneRecording", &Pipeline::parallelSceneRecording}};

    const Members<Pipeline, uint32_t> pipelineCounts{
        {"asyncComputeQueueFamily", &Pipeline::asyncComputeQueueFamily},
        {"shadowTileCount", &Pipeline::shadowTileCount},
        {"shadowThreadsUsed", &Pipeline::shadowThreadsUsed},
        {"sceneSecondaryCount", &Pipeline::sceneSecondaryCount},
        {"workerThreadCount", &Pipeline::workerThreadCount}};

    const Members<Pipeline, float> pipelineTimes{
        {"shadowRecordingUs", &Pipeline::shadowRecordingUs},
        {"sceneRecordingUs", &Pipeline::sceneRecordingUs}};

    const Members<Shadow, uint32_t> shadowCasters{
        {"activeShadowCasters", &Shadow::activeShadowCasters},
        {"activeShadowViews", &Shadow::activeShadowViews},
        {"pointLightCount", &Shadow::pointLightCount},
        {"spotLightCount", &Shadow::spotLightCount},
        {"pointResolution", &Shadow::pointResolution}};

    const Members<Shadow, uint32_t> shadowCache{
        {"totalStaticLights", &Shadow::totalStaticLights},
        {"renderedThisFrame", &Shadow::renderedThisFrame},
        {"totalPages", &Shadow::totalPages},
        {"renderedPages", &Shadow::renderedPages},
        {"cachedPages", &Shadow::cachedPages},
        {"staticPagesRendered", &Shadow::staticPagesRendered},
        {"dynamicPagesRendered", &Shadow::dynamicPagesRendered},
        {"tileCopiesThisFrame", &Shadow::tileCopiesThisFrame},
        {"dynamicTilesAllocated", &Shadow::dynamicTilesAllocated}};

    const Members<RayTraced, float> rayTracedFloats{
        {"rayDispatchMs", &RayTraced::rayDispatchMs},
        {"denoiserMs", &RayTraced::denoiserMs},
        {"totalRTShadowMs", &RayTraced::totalRTShadowMs},
        {"blasBuildMs", &RayTraced::blasBuildMs},
        {"tlasBuildMs", &RayTraced::tlasBuildMs},
        {"budgetMs", &RayTraced::budgetMs},
        {"currentMaxRayDistance", &RayTraced::currentMaxRayDistance}};

    const Members<RayTraced, uint64_t> rayTracedSizes{
        {"blasTotalBytes", &RayTraced::blasTotalBytes},
        {"tlasTotalBytes", &RayTraced::tlasTotalBytes},
        {"scratchPeakBytes", &RayTraced::scratchPeakBytes}};

    const Members<RayTraced, uint32_t> rayTracedCounts{
        {"blasCount", &RayTraced::blasCount},
        {"tlasInstanceCount", &RayTraced::tlasInstanceCount},
        {"framesOverBudget", &RayTraced::framesOverBudget},
        {"framesUnderBudget", &RayTraced::framesUnderBudget}};

    const Members<RayTraced, bool> rayTracedFlags{
        {"asMemoryOverBudget", &RayTraced::asMemoryOverBudget},
        {"isThrottled", &RayTraced::isThrottled}};

    // ------------------------------------------------------------------
    // The fake engine
    // ------------------------------------------------------------------

    struct FakeStatsEngine
    {
        Culling culling;
        services::TerrainDrawHealth health;
        Pipeline pipeline;
        types::RenderSettings scene = types::RenderSettings::createDefault();
        Shadow shadow;
        lightstreaming::ShadowStreamingStats streaming;
        RayTraced rayTraced;
        bool lightsRunning = true;
        render::lighting::LightStreamingStats lights;
        Config config;
        services::BillboardRenderStats billboards;
        services::PipelineWarmupStats warmup;

        std::vector<std::string> queries;       // the culling queries, in order
        std::vector<Config> configCommands;

        void registerHandlers()
        {
            auto& d = events::EventDispatcher::instance();
            d.registerQueryHandler<events::render::GetCullingStatsQuery>(
                [this](const events::render::GetCullingStatsQuery&)
                {
                    queries.push_back("culling");
                    return culling;
                });
            d.registerQueryHandler<events::render::GetTerrainDrawHealthQuery>(
                [this](const events::render::GetTerrainDrawHealthQuery&)
                {
                    queries.push_back("terrainDrawHealth");
                    return health;
                });
            d.registerQueryHandler<events::render::GetGPUPipelineStatusQuery>(
                [this](const events::render::GetGPUPipelineStatusQuery&)
                {
                    queries.push_back("gpuPipeline");
                    return pipeline;
                });
            d.registerQueryHandler<events::scene::GetRenderSettingsQuery>(
                [this](const events::scene::GetRenderSettingsQuery&) { return scene; });
            d.registerQueryHandler<events::render::GetShadowStatsQuery>(
                [this](const events::render::GetShadowStatsQuery&) { return shadow; });
            d.registerQueryHandler<events::render::GetRTShadowStatsQuery>(
                [this](const events::render::GetRTShadowStatsQuery&) { return rayTraced; });
            d.registerQueryHandler<lightstreaming::GetShadowStreamingStatsQuery>(
                [this](const lightstreaming::GetShadowStreamingStatsQuery&) { return streaming; });
            d.registerQueryHandler<lightstreaming::IsLightStreamingRunningQuery>(
                [this](const lightstreaming::IsLightStreamingRunningQuery&) { return lightsRunning; });
            d.registerQueryHandler<lightstreaming::GetLightStreamingStatsQuery>(
                [this](const lightstreaming::GetLightStreamingStatsQuery&) { return lights; });
            d.registerQueryHandler<lightstreaming::GetLightStreamingConfigQuery>(
                [this](const lightstreaming::GetLightStreamingConfigQuery&) { return config; });
            d.registerCommandHandler<lightstreaming::SetLightStreamingConfigCommand>(
                [this](const lightstreaming::SetLightStreamingConfigCommand& command)
                {
                    configCommands.push_back(command.config);
                    // OffScreenController drops the command while there is no light stream manager.
                    if (lightsRunning)
                    {
                        config = command.config;
                    }
                });
            d.registerQueryHandler<events::render::GetBillboardStatsQuery>(
                [this](const events::render::GetBillboardStatsQuery&) { return billboards; });
            d.registerQueryHandler<events::render::GetPipelineWarmupStatsQuery>(
                [this](const events::render::GetPipelineWarmupStatsQuery&) { return warmup; });
        }
    };

    struct RenderStatsFixture
    {
        DispatcherScope dispatcherScope;
        FakeStatsEngine engine;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        RenderStatsFixture()
        {
            engine.registerHandlers();
            const mcp::tools::ToolContext context{queue};
            mcp::tools::registerRenderStatsTools(registry, context);
        }

        mcp::ToolResult call(const char* name, const json& args)
        {
            const auto found = registry.find(name);
            REQUIRE(found != nullptr);
            return found->handler(args);
        }

        json callOk(const char* name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            INFO(name << " failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        std::string argError(const char* name, const json& args)
        {
            try
            {
                call(name, args);
            }
            catch (const mcp::ArgError& e)
            {
                return e.what();
            }
            catch (const std::exception& e)
            {
                return std::string("<not an ArgError: ") + e.what() + ">";
            }
            return "<no error>";
        }
    };

    services::PerLightShadowInfo shadowLight(uint32_t entityId, uint32_t type, uint32_t pagesAllocated)
    {
        services::PerLightShadowInfo info;
        info.entityId = entityId;
        info.type = type;
        info.pagesAllocated = pagesAllocated;
        info.pagesDirty = 1;
        info.pagesCached = pagesAllocated - 1;
        return info;
    }

    std::vector<std::string> keysOf(const json& object)
    {
        std::vector<std::string> keys;
        for (auto it = object.begin(); it != object.end(); ++it)
        {
            keys.push_back(it.key());
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }
}

TEST_SUITE("McpRenderStats")
{
    TEST_CASE("stats_culling reports every field under its own key")
    {
        RenderStatsFixture f;
        Culling& stats = f.engine.culling;
        number(stats, bvhCounts, 6000000000.0);
        number(stats.gpuDriven, gpuCounts, 100.0);
        number(stats.gpuDriven, gpuSizes, 5000000000.0); // above 2^32
        stats.gpuDriven.objectsLOD0 = 11;
        stats.gpuDriven.objectsLOD1 = 12;
        stats.gpuDriven.objectsLOD2 = 13;
        stats.gpuDriven.objectsLOD3 = 14;
        number(stats.terrain, terrainTimes, 12.5);
        number(stats.terrain, terrainCounts, 200.0);
        number(stats.terrain, terrainSizes, 7000000000.0);
        stats.terrain.lodCount0 = 21;
        stats.terrain.lodCount1 = 22;
        stats.terrain.lodCount2 = 23;
        stats.terrain.lodCount3 = 24;
        stats.terrain.lodCount4 = 25;
        stats.terrain.lodCount5 = 26;
        number(stats.water, waterTimes, 30.25);
        number(stats.textureStream, textureCounts, 300.0);
        number(stats.textureStream, textureSizes, 8000000000.0);
        number(f.engine.pipeline, pipelineCounts, 400.0);
        number(f.engine.pipeline, pipelineTimes, 40.75);

        stats.activeCameraId = 3;
        services::CameraCullingStats camera;
        camera.cameraId = 3;
        camera.isActive = true;
        camera.bvhBuilt = true;
        camera.totalMeshEntities = 77;
        stats.cameraStats = {services::CameraCullingStats{}, camera};

        const json out = f.callOk("stats_culling", json::object());
        CHECK(keysOf(out) == std::vector<std::string>{"bvh", "cameras", "describes", "drawCalls", "gpuDriven", "gpuPipeline",
                                                      "terrain", "textureStreaming", "water"});

        checkNumbers(out.at("bvh"), bvhCounts, 6000000000.0);
        CHECK(out.at("bvh").size() == bvhCounts.size());

        const json& gpu = out.at("gpuDriven");
        checkNumbers(gpu, gpuCounts, 100.0);
        checkNumbers(gpu, gpuSizes, 5000000000.0);
        CHECK(gpu.at("objectsPerLod") == json::array({11, 12, 13, 14}));
        CHECK(gpu.size() == gpuCounts.size() + gpuSizes.size() + gpuFlags.size() + 1);

        const json& terrain = out.at("terrain");
        checkNumbers(terrain, terrainTimes, 12.5);
        checkNumbers(terrain, terrainCounts, 200.0);
        checkNumbers(terrain, terrainSizes, 7000000000.0);
        CHECK(terrain.at("lodCounts") == json::array({21, 22, 23, 24, 25, 26}));
        CHECK(terrain.size() == terrainTimes.size() + terrainCounts.size() + terrainSizes.size() + 2);

        checkNumbers(out.at("water"), waterTimes, 30.25);
        CHECK(out.at("water").size() == waterTimes.size());

        checkNumbers(out.at("textureStreaming"), textureCounts, 300.0);
        checkNumbers(out.at("textureStreaming"), textureSizes, 8000000000.0);
        CHECK(out.at("textureStreaming").size() == textureCounts.size() + textureSizes.size());

        checkNumbers(out.at("gpuPipeline"), pipelineCounts, 400.0);
        checkNumbers(out.at("gpuPipeline"), pipelineTimes, 40.75);
        CHECK(out.at("gpuPipeline").size() == pipelineCounts.size() + pipelineTimes.size() + pipelineFlags.size());

        const json& cameras = out.at("cameras");
        CHECK(cameras.at("activeCameraId") == 3);
        REQUIRE(cameras.at("list").size() == 2);
        CHECK(cameras.at("list").at(1) == json{{"cameraId", 3},
                                               {"isActive", true},
                                               {"frustumReady", false},
                                               {"bvhBuilt", true},
                                               {"totalMeshEntities", 77}});

        CHECK(keysOf(out.at("describes")) == std::vector<std::string>{"cpuValues", "drawCalls", "gpuCounters"});
    }

    TEST_CASE("stats_culling keeps every switch on its own key")
    {
        const std::vector<std::string> gpuDriven{"gpuDriven"};
        checkFlags<Gpu>(gpuFlags, [&gpuDriven](const Gpu& value)
        {
            Culling stats;
            stats.gpuDriven = value;
            return renderstats::cullingJson(stats, {}, {}, gpuDriven).at("gpuDriven");
        });

        const std::vector<std::string> gpuPipeline{"gpuPipeline"};
        checkFlags<Pipeline>(pipelineFlags, [&gpuPipeline](const Pipeline& value)
        {
            return renderstats::cullingJson({}, {}, value, gpuPipeline).at("gpuPipeline");
        });
    }

    TEST_CASE("stats_culling names the draw-call categories in enum order")
    {
        RenderStatsFixture f;
        // 1 + 2 + ... + 13 = 91.
        REQUIRE(f.engine.culling.drawCallsByCategory.size() == 13);
        for (std::size_t i = 0; i < 13; ++i)
        {
            f.engine.culling.drawCallsByCategory[i] = static_cast<uint32_t>(i + 1);
        }
        f.engine.culling.totalDrawCalls = 91;

        const json out = f.callOk("stats_culling", {{"sections", {"drawCalls"}}});
        CHECK(out.at("drawCalls").at("total") == 91);
        const json& byCategory = out.at("drawCalls").at("byCategory");
        REQUIRE(byCategory.size() == 13);
        for (std::size_t i = 0; i < 13; ++i)
        {
            const std::string name = byCategory.at(i).at("category").get<std::string>();
            CHECK(name == render::drawCategoryName(static_cast<render::DrawCategory>(i)));
            CHECK(name != "?");
            CHECK(byCategory.at(i).at("drawCalls") == i + 1);
        }
        CHECK(byCategory.at(0).at("category") == "Meshes");
        CHECK(byCategory.at(12).at("category") == "Virtual Texture");
    }

    TEST_CASE("stats_culling reads only what the asked sections need")
    {
        RenderStatsFixture f;

        json out = f.callOk("stats_culling", {{"sections", {"water", "drawCalls"}}});
        CHECK(keysOf(out) == std::vector<std::string>{"describes", "drawCalls", "water"});
        CHECK(f.engine.queries == std::vector<std::string>{"culling"});

        f.engine.queries.clear();
        out = f.callOk("stats_culling", {{"sections", {"gpuPipeline"}}});
        CHECK(keysOf(out) == std::vector<std::string>{"describes", "gpuPipeline"});
        CHECK(f.engine.queries == std::vector<std::string>{"gpuPipeline"});

        f.engine.queries.clear();
        out = f.callOk("stats_culling", {{"sections", {"TERRAIN"}}});
        CHECK(keysOf(out) == std::vector<std::string>{"describes", "terrain"});
        CHECK(f.engine.queries == std::vector<std::string>{"culling", "terrainDrawHealth"});

        f.engine.queries.clear();
        f.callOk("stats_culling", json::object());
        CHECK(f.engine.queries == std::vector<std::string>{"culling", "terrainDrawHealth", "gpuPipeline"});
    }

    TEST_CASE("stats_culling refuses a bad section filter before it reads anything")
    {
        RenderStatsFixture f;

        const std::string unknown = f.argError("stats_culling", {{"sections", {"water", "bogus"}}});
        CHECK(contains(unknown, "'bogus'"));
        CHECK(contains(unknown, "cameras, bvh, gpuDriven, terrain, water, textureStreaming, drawCalls, gpuPipeline"));

        CHECK(contains(f.argError("stats_culling", {{"sections", json::array()}}), "at least one section"));
        CHECK(contains(f.argError("stats_culling", {{"sections", "water"}}), "array of strings"));
        CHECK(contains(f.argError("stats_culling", {{"section", {"water"}}}), "unknown argument 'section'"));
        CHECK(f.engine.queries.empty());
    }

    TEST_CASE("stats_culling reports the terrain draw canary")
    {
        RenderStatsFixture f;
        f.engine.health = {.available = true,
                           .mainViewHeartbeat = 7,
                           .silentDispatches = 600,
                           .silentDispatchLimit = 601,
                           .alarm = true};
        const json out = f.callOk("stats_culling", {{"sections", {"terrain"}}});
        CHECK(out.at("terrain").at("drawHealth") == json{{"available", true},
                                                         {"mainViewHeartbeat", 7},
                                                         {"silentDispatches", 600},
                                                         {"silentDispatchLimit", 601},
                                                         {"alarm", true}});
    }

    TEST_CASE("stats_culling sums up only the sections that are present")
    {
        RenderStatsFixture f;
        f.engine.culling.totalDrawCalls = 91;
        f.engine.culling.gpuDriven.enabled = true;
        f.engine.culling.gpuDriven.totalObjects = 500;
        f.engine.culling.gpuDriven.visibleObjects = 120;
        f.engine.culling.terrain.totalTiles = 64;
        f.engine.culling.terrain.culledTiles = 40;

        CHECK(f.call("stats_culling", json::object()).text ==
              "91 draw calls; 120 of 500 objects visible; terrain 24 of 64 tiles.");
        CHECK(f.call("stats_culling", {{"sections", {"drawCalls"}}}).text == "91 draw calls.");
        CHECK(f.call("stats_culling", {{"sections", {"bvh"}}}).text == "Read bvh.");

        f.engine.culling.gpuDriven.enabled = false;
        f.engine.health.alarm = true;
        CHECK(f.call("stats_culling", {{"sections", {"terrain"}}}).text ==
              "terrain 24 of 64 tiles; terrain draw alarm raised; GPU-driven renderer inactive.");
        CHECK(f.call("stats_culling", {{"sections", {"drawCalls"}}}).text == "91 draw calls.");
    }

    TEST_CASE("stats_shadows reports every counter and leaves out the two nothing writes")
    {
        RenderStatsFixture f;
        f.engine.scene.rtShadows.enabled = true;
        f.engine.shadow.atlasWidth = 8192;
        f.engine.shadow.atlasHeight = 4096;
        f.engine.shadow.atlasUtilization = 0.375f;
        number(f.engine.shadow, shadowCasters, 100.0);
        number(f.engine.shadow, shadowCache, 200.0);
        f.engine.streaming = {.pagesAllocatedThisFrame = 7, .pagesEvictedThisFrame = 3, .pendingPages = 2,
                              .poolUtilization = 0.25f};
        number(f.engine.rayTraced, rayTracedFloats, 1.5);
        number(f.engine.rayTraced, rayTracedSizes, 5000000000.0);
        number(f.engine.rayTraced, rayTracedCounts, 300.0);
        f.engine.rayTraced.currentSpatialPasses = 4;

        const json out = f.callOk("stats_shadows", json::object());
        CHECK(out.at("enabled") == true);
        CHECK(out.at("warnings").empty());
        CHECK(out.at("pool") == json{{"atlasWidth", 8192}, {"atlasHeight", 4096}, {"atlasUtilization", 0.375}});

        checkNumbers(out.at("casters"), shadowCasters, 100.0);
        CHECK(out.at("casters").size() == shadowCasters.size());
        checkNumbers(out.at("cache"), shadowCache, 200.0);
        CHECK(out.at("cache").size() == shadowCache.size());
        CHECK_FALSE(out.at("cache").contains("cachedShadowMaps"));
        CHECK_FALSE(out.at("cache").contains("skippedThisFrame"));

        CHECK(out.at("streaming") == json{{"pagesAllocatedThisFrame", 7},
                                          {"pagesEvictedThisFrame", 3},
                                          {"pendingPages", 2},
                                          {"poolUtilization", 0.25}});

        const json& rayTraced = out.at("rayTraced");
        CHECK(rayTraced.at("enabled") == true);
        CHECK(rayTraced.at("currentSpatialPasses") == 4);
        checkNumbers(rayTraced, rayTracedFloats, 1.5);
        checkNumbers(rayTraced, rayTracedSizes, 5000000000.0);
        checkNumbers(rayTraced, rayTracedCounts, 300.0);
        CHECK(rayTraced.size() ==
              rayTracedFloats.size() + rayTracedSizes.size() + rayTracedCounts.size() + rayTracedFlags.size() + 2);

        checkFlags<RayTraced>(rayTracedFlags, [](const RayTraced& value)
        {
            return renderstats::shadowsJson({}, {}, value, true, true, 0).at("rayTraced");
        });
    }

    TEST_CASE("stats_shadows lists the lights with the most pages first and says when it cut the list")
    {
        RenderStatsFixture f;
        f.engine.shadow.perLightInfo = {shadowLight(5, 1, 4), shadowLight(9, 0, 64), shadowLight(2, 7, 4)};

        json out = f.callOk("stats_shadows", {{"maxLights", 2}});
        REQUIRE(out.at("perLight").size() == 2);
        CHECK(out.at("perLight").at(0) == json{{"entityId", 9},
                                               {"type", "Directional"},
                                               {"pagesAllocated", 64},
                                               {"pagesDirty", 1},
                                               {"pagesCached", 63}});
        CHECK(out.at("perLight").at(1).at("entityId") == 2);
        CHECK(out.at("perLight").at(1).at("type") == "Unknown");
        CHECK(out.at("perLightTotal") == 3);
        CHECK(out.at("perLightTruncated") == true);

        out = f.callOk("stats_shadows", json::object());
        REQUIRE(out.at("perLight").size() == 3);
        CHECK(out.at("perLight").at(2).at("entityId") == 5);
        CHECK(out.at("perLight").at(2).at("type") == "Spot");
        CHECK(out.at("perLightTruncated") == false);

        out = f.callOk("stats_shadows", {{"maxLights", 0}});
        CHECK(out.at("perLight") == json::array());
        CHECK(out.at("perLightTotal") == 3);
        CHECK(out.at("perLightTruncated") == true);

        f.callOk("stats_shadows", {{"maxLights", 1024}});
        CHECK(contains(f.argError("stats_shadows", {{"maxLights", -1}}), "between 0 and 1024"));
        CHECK(contains(f.argError("stats_shadows", {{"maxLights", 1025}}), "between 0 and 1024"));
        CHECK(contains(f.argError("stats_shadows", {{"lights", 3}}), "unknown argument 'lights'"));
    }

    TEST_CASE("stats_shadows says when shadows are off")
    {
        RenderStatsFixture f;
        // Quality Off means off, whatever the enabled flag says.
        f.engine.scene.shadows.enabled = true;
        f.engine.scene.shadows.quality = types::ShadowQuality::Off;
        f.engine.scene.rtShadows.enabled = false;

        const json out = f.callOk("stats_shadows", json::object());
        CHECK(out.at("enabled") == false);
        CHECK(out.at("rayTraced").at("enabled") == false);
        REQUIRE(out.at("warnings").size() == 1);
        CHECK(contains(out.at("warnings").at(0).get<std::string>(), "Shadows are off"));

        f.engine.scene.shadows.quality = types::ShadowQuality::High;
        f.engine.scene.shadows.enabled = false;
        CHECK(f.callOk("stats_shadows", json::object()).at("enabled") == false);
    }

    TEST_CASE("stats_lights reports the fragmentation as a percent")
    {
        RenderStatsFixture f;
        f.engine.lights = {.registeredPointLights = 40,
                           .registeredSpotLights = 30,
                           .activePointLights = 20,
                           .activeSpotLights = 10,
                           .excludedByBudget = 5,
                           .pointPoolUtilization = 0.5f,
                           .spotPoolUtilization = 0.75f,
                           .pointFragmentation = 37.5f,
                           .spotFragmentation = 12.5f};

        const json out = f.callOk("stats_lights", json::object());
        CHECK(out.at("running") == true);
        CHECK(out.at("warnings").empty());
        CHECK(out.at("stats") == json{{"registeredPointLights", 40},
                                      {"registeredSpotLights", 30},
                                      {"activePointLights", 20},
                                      {"activeSpotLights", 10},
                                      {"excludedByBudget", 5},
                                      {"pointPoolUtilization", 0.5},
                                      {"spotPoolUtilization", 0.75},
                                      {"pointFragmentationPercent", 37.5},
                                      {"spotFragmentationPercent", 12.5}});
        CHECK(f.call("stats_lights", json::object()).text == "30 of 70 streamed lights active, 5 excluded by the budget.");
        CHECK(contains(f.argError("stats_lights", {{"x", 1}}), "unknown argument 'x'"));
    }

    TEST_CASE("stats_lights says when light streaming does not run")
    {
        RenderStatsFixture f;
        f.engine.lightsRunning = false;
        const json out = f.callOk("stats_lights", json::object());
        CHECK(out.at("running") == false);
        REQUIRE(out.at("warnings").size() == 1);
        CHECK(out.at("config") == json{{"maxPointLights", 1024},
                                       {"maxSpotLights", 512},
                                       {"distanceWeight", 1.0},
                                       {"intensityWeight", 0.5},
                                       {"radiusWeight", 0.3},
                                       {"shadowWeight", 2.0},
                                       {"staticBonus", 0.3},
                                       {"staticHysteresisMultiplier", 2.0},
                                       {"hysteresisMargin", 0.05}});
    }

    TEST_CASE("lights_streaming_set changes only the given keys, once")
    {
        RenderStatsFixture f;
        const json args{{"maxPointLights", 2048}, {"distanceWeight", 0.1}};

        json out = f.callOk("lights_streaming_set", args);
        CHECK(out.at("changed") == true);
        CHECK(out.at("diff") == args);
        REQUIRE(f.engine.configCommands.size() == 1);
        const Config& sent = f.engine.configCommands.front();
        CHECK(sent.maxPointLights == 2048);
        CHECK(sent.distanceWeight == 0.1f);
        const Config defaults;
        CHECK(sent.maxSpotLights == defaults.maxSpotLights);
        CHECK(sent.intensityWeight == defaults.intensityWeight);
        CHECK(sent.radiusWeight == defaults.radiusWeight);
        CHECK(sent.shadowWeight == defaults.shadowWeight);
        CHECK(sent.staticBonus == defaults.staticBonus);
        CHECK(sent.staticHysteresisMultiplier == defaults.staticHysteresisMultiplier);
        CHECK(sent.hysteresisMargin == defaults.hysteresisMargin);
        CHECK(out.at("config").at("distanceWeight") == 0.1);
        CHECK(out.at("config").size() == 9);

        out = f.callOk("lights_streaming_set", args);
        CHECK(out.at("changed") == false);
        CHECK(out.at("diff").empty());
        CHECK(f.engine.configCommands.size() == 1);
    }

    TEST_CASE("lights_streaming_set starts from the defaults with reset")
    {
        RenderStatsFixture f;
        f.engine.config.maxSpotLights = 100;

        const json out = f.callOk("lights_streaming_set", {{"reset", true}, {"staticBonus", 1}});
        CHECK(out.at("diff") == json{{"maxSpotLights", 512}, {"staticBonus", 1.0}});
        REQUIRE(f.engine.configCommands.size() == 1);
        CHECK(f.engine.configCommands.front().maxSpotLights == 512);
        CHECK(f.engine.configCommands.front().staticBonus == 1.0f);

        f.engine.config = Config{};
        CHECK(f.callOk("lights_streaming_set", {{"reset", true}}).at("changed") == false);
        CHECK(f.engine.configCommands.size() == 1);
    }

    TEST_CASE("lights_streaming_set keeps a live value outside its range until that key is set")
    {
        // A slider of the Light Streaming window accepts any typed number.
        RenderStatsFixture f;
        f.engine.config.distanceWeight = 7.5f;

        CHECK(f.callOk("lights_streaming_set", {{"distanceWeight", 7.5}}).at("changed") == false);
        CHECK(f.engine.configCommands.empty());

        f.callOk("lights_streaming_set", {{"maxPointLights", 64}});
        REQUIRE(f.engine.configCommands.size() == 1);
        CHECK(f.engine.configCommands.front().distanceWeight == 7.5f);
    }

    TEST_CASE("lights_streaming_set refuses while light streaming does not run")
    {
        RenderStatsFixture f;
        f.engine.lightsRunning = false;
        const mcp::ToolResult result = f.call("lights_streaming_set", {{"maxPointLights", 2048}});
        CHECK(result.isError);
        CHECK(contains(result.text, "not running"));
        CHECK(contains(result.text, "nothing was changed"));
        CHECK(f.engine.configCommands.empty());
    }

    TEST_CASE("lights_streaming_set refuses bad arguments whether or not light streaming runs")
    {
        RenderStatsFixture f;
        for (const bool running : {true, false})
        {
            INFO("running " << running);
            f.engine.lightsRunning = running;
            CHECK(contains(f.argError("lights_streaming_set", {{"maxPointLights", 63}}), "maxPointLights"));
            CHECK(contains(f.argError("lights_streaming_set", {{"maxPointLights", 4097}}), "maxPointLights"));
            CHECK(contains(f.argError("lights_streaming_set", {{"hysteresisMargin", 0.6}}), "hysteresisMargin"));
            CHECK(contains(f.argError("lights_streaming_set", {{"maxSpotLights", 100.5}}), "maxSpotLights"));
            CHECK(contains(f.argError("lights_streaming_set", {{"maxLights", 100}}), "unknown argument 'maxLights'"));
            CHECK(contains(f.argError("lights_streaming_set", {{"reset", 1}}), "reset"));
            CHECK(contains(f.argError("lights_streaming_set", json::object()), "nothing to change"));
            CHECK(contains(f.argError("lights_streaming_set", {{"reset", false}}), "nothing to change"));
            // One bad key refuses the good one too.
            CHECK(contains(f.argError("lights_streaming_set", {{"maxSpotLights", 64}, {"staticBonus", 3}}), "staticBonus"));
        }
        CHECK(f.engine.configCommands.empty());
    }

    TEST_CASE("the light streaming table has the window's ranges and accepts its own defaults")
    {
        struct Range
        {
            std::string key;
            double min;
            double max;
        };
        const std::vector<Range> expected{
            {"maxPointLights", 64.0, 4096.0}, {"maxSpotLights", 32.0, 2048.0},   {"distanceWeight", 0.0, 5.0},
            {"intensityWeight", 0.0, 5.0},    {"radiusWeight", 0.0, 5.0},        {"shadowWeight", 0.0, 10.0},
            {"staticBonus", 0.0, 2.0},        {"staticHysteresisMultiplier", 1.0, 5.0},
            {"hysteresisMargin", 0.0, 0.5}};

        const env::SectionTable<Config>& table = renderstats::lightStreamingTable();
        REQUIRE(table.fields.size() == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            INFO(expected[i].key);
            CHECK(std::string(table.fields[i].key) == expected[i].key);
            CHECK(table.fields[i].min == expected[i].min);
            CHECK(table.fields[i].max == expected[i].max);
            for (const double bound : {expected[i].min, expected[i].max})
            {
                const Config patched = env::strictPatch(table, Config{}, json{{expected[i].key, bound}}, "");
                CHECK(env::toJson(table, patched).at(expected[i].key).get<double>() == bound);
            }
        }

        const json defaults = env::toJson(table, Config{});
        CHECK(defaults.size() == 9);
        CHECK(env::toJson(table, env::strictPatch(table, Config{}, defaults, "")) == defaults);
    }

    TEST_CASE("stats_render_misc leaves out the billboard counters nothing writes")
    {
        RenderStatsFixture f;
        f.engine.billboards.totalInstances = 9;
        f.engine.billboards.visibleInstances = 6;
        f.engine.billboards.renderingEnabled = false;
        f.engine.warmup = {.total = 40, .completed = 12, .active = true};

        const json out = f.callOk("stats_render_misc", json::object());
        CHECK(out == json{{"billboards", {{"renderingEnabled", false}, {"totalInstances", 9}, {"visibleInstances", 6}}},
                          {"pipelineWarmup", {{"total", 40}, {"completed", 12}, {"active", true}}}});
        CHECK(contains(f.argError("stats_render_misc", {{"x", 1}}), "unknown argument 'x'"));
    }

    TEST_CASE("the render stats tools are registered on the main thread with closed schemas")
    {
        RenderStatsFixture f;
        const std::vector<std::pair<const char*, bool>> expected{{"stats_culling", true},
                                                                 {"stats_shadows", true},
                                                                 {"stats_lights", true},
                                                                 {"lights_streaming_set", false},
                                                                 {"stats_render_misc", true}};
        CHECK(f.registry.size() == expected.size());
        for (const auto& [name, readOnly] : expected)
        {
            const std::string toolName = name;
            INFO(toolName);
            const auto tool = f.registry.find(toolName);
            REQUIRE(tool != nullptr);
            CHECK(tool->readOnly == readOnly);
            CHECK_FALSE(tool->destructive);
            CHECK(tool->affinity == mcp::ThreadAffinity::Main);
            CHECK(tool->inputSchema.at("type") == "object");
            CHECK(tool->inputSchema.at("additionalProperties") == false);
            CHECK(tool->inputSchema.at("properties").is_object());
        }

        const json sections = f.registry.find("stats_culling")->inputSchema.at("properties").at("sections");
        CHECK(sections.at("minItems") == 1);
        CHECK(sections.at("items").at("enum").size() == 8);
        const json maxLights = f.registry.find("stats_shadows")->inputSchema.at("properties").at("maxLights");
        CHECK(maxLights.at("minimum") == 0);
        CHECK(maxLights.at("maximum") == 1024);
        // The nine config keys and reset.
        const json config = f.registry.find("lights_streaming_set")->inputSchema.at("properties");
        CHECK(config.size() == 10);
        CHECK(config.at("reset").at("type") == "boolean");
        CHECK(config.at("maxPointLights").at("type") == "integer");
    }

    TEST_CASE("the light streaming service answers the shadow streaming and running queries")
    {
        class FakeProvider : public services::ILightStreamingProvider
        {
        public:
            void setLightStreamingConfig(const Config&) override {}
            Config getLightStreamingConfig() const override { return {}; }
            render::lighting::LightStreamingStats getLightStreamingStats() const override { return {}; }
            void registerSectorLights(uint64_t, const std::vector<uint32_t>&) override {}
            void unregisterSectorLights(uint64_t) override {}
            lightstreaming::ShadowStreamingStats getShadowStreamingStats() const override
            {
                return {.pagesAllocatedThisFrame = 7, .pagesEvictedThisFrame = 3, .pendingPages = 2,
                        .poolUtilization = 0.25f};
            }
            bool isLightStreamingRunning() const override { return true; }
        };

        DispatcherScope scope;
        FakeProvider provider;
        services::LightStreamingServiceImpl service(&provider);
        service.registerEventHandlers();

        auto& dispatcher = events::EventDispatcher::instance();
        const lightstreaming::ShadowStreamingStats stats =
            dispatcher.query(lightstreaming::GetShadowStreamingStatsQuery{});
        CHECK(stats.pagesAllocatedThisFrame == 7);
        CHECK(stats.pagesEvictedThisFrame == 3);
        CHECK(stats.pendingPages == 2);
        CHECK(stats.poolUtilization == 0.25f);
        CHECK(dispatcher.query(lightstreaming::IsLightStreamingRunningQuery{}));
    }
}
