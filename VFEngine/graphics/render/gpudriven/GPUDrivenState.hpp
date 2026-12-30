#pragma once

// VK-1443: per-subsystem state structs for GPUDrivenRenderer, extracted out of
// GPUDrivenRenderer.hpp to slim that header. These are purely the private nested
// state aggregates; they carry no behavior. Promoted to render::gpudriven::detail
// (still nested inside render::gpudriven, so the unqualified type lookups the
// structs relied on while nested in GPUDrivenRenderer continue to resolve).

#include "GPUDrivenTypes.hpp"
#include "terrain/TerrainMeshShaderPipeline.hpp"
#include "terrain/TerrainMeshBuffer.hpp"
#include "terrain/TerrainGPUAdapter.hpp"
#include "terrain/TerrainStreamManager.hpp"
#include "../water/WaterPipeline.hpp"
#include "../water/WaterMeshBuffer.hpp"
#include "../water/WaterGPUTypes.hpp"
#include "../water/OceanFFT.hpp"
#include "../water/WaterRefractionResources.hpp"
#include "../water/WaterCausticsResources.hpp"
#include "../water/WaterShoreDepthResources.hpp"
#include "../water/WaterRippleSim.hpp"
#include "../../../utilities/water/ShoreWaveMath.hpp"
#include "../vegetation/WindSystem.hpp"
#include "../vegetation/VegetationBufferManager.hpp"
#include "../vegetation/GrassStreamManager.hpp"
#include "billboard/BillboardBufferManager.hpp"
#include "billboard/BillboardMeshShaderPipeline.hpp"
#include "billboard/BillboardGPUTypes.hpp"
#include "billboard/BillboardStreamManager.hpp"
#include "vegetation/GrassConfig.hpp"
#include "vegetation/VegetationTypes.hpp"
#include "../material/MaterialPBRExtractor.hpp"
#include "material/MaterialManager.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include "../../core/GraphicsConstants.hpp"
#include "../../core/RetryTable.hpp"
#include "../../core/TextureKey.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <array>
#include <vector>
#include <string>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <cstdint>

namespace material
{
    struct MaterialData;
}

namespace render::mesh
{
    class MaterialTextureCache;
}

namespace terrain
{
    class TerrainTile;
}

namespace render::vegetation
{
    class GrassMeshShaderPipeline;
    class WindSystem;
}

namespace render::gpudriven::detail
{
    struct TerrainState
    {
        std::unique_ptr<TerrainMeshBuffer> meshBuffer;
        std::unique_ptr<TerrainMeshShaderPipeline> pipeline;
        std::unique_ptr<TerrainGPUAdapter> adapter;
        std::unique_ptr<TerrainStreamManager> streamManager;
        std::vector<TerrainTileGPUData> tileData;
        // Adapter buildGPUTileData version last copied into tileData/the pipeline SSBO. 0 means
        // "nothing uploaded" and forces the next non-empty build to upload (the adapter's version
        // starts at 1, so 0 never collides) — required because the empty-visible-set paths clear
        // tileData without going through buildGPUTileData.
        uint64_t lastUploadedTileDataVersion = 0;
        bool renderingEnabled = true;
        float lodBias = 1.0f;
        float errorThreshold = 2.0f;
        float textureScale = 0.1f;
        // VK-1415: layer bit tested against the current view's cullingMask (RTT views can exclude terrain).
        uint32_t renderLayer = 0;
        // Terrain as a shadow CASTER (gates the VSM terrain raster); receiving is unaffected.
        bool castShadows = true;
        // VK-1610: two flags, because "the user allows detail maps" and "this terrain actually
        // has any" are different questions. `detailMapsAllowed` is the render setting; `detailMaps`
        // is what the shader permutation, the bindless registration gate and the RVT plane layout
        // were last built with — `allowed && the material carries normal/emission maps`. Keeping
        // them apart is what stops terrain with no detail maps from paying the four-plane RVT
        // (20 B/texel instead of 8, i.e. 400 resident pages instead of 1024) for nothing.
        bool detailMapsAllowed = true;
        bool detailMaps = false;
        // VK-1620: whether the RVT pool that is currently built carries the world-height plane.
        // Same "effective, not requested" role detailMaps plays above — the setting lives in
        // VTCache::rvtWorldHeight and this is `setting && the device supports R16_UNORM as a
        // colour attachment`. Every terrainRVTLayout() call must read THIS, or the baker's MRT
        // count and the pool's plane count silently disagree.
        bool rvtWorldHeight = false;
        std::string currentMaterialPath;
        std::vector<TerrainLayerGPUData> layerData;
        std::vector<core::TextureKey> missingTextures; // of these layers: they are asked for again every frame
        // VK-1611: the material-global anti-tiling scalars last uploaded to the weight-map set's
        // binding 2, kept here because the composite permutation is derived from them (a rescale
        // strength of 0 means the extra textureGrad is never compiled) and the derivation runs
        // separately from the upload.
        TerrainAntiTilingGPUData antiTiling{};
        // VK-1625: the material-global POM-lite scalars last uploaded to set 11 binding 7, kept here
        // for the same reason antiTiling is — the TERRAIN_PARALLAX permutation is derived from the
        // RESOLVED depth (0 means the march is not compiled at all), and that derivation runs in
        // syncTerrainCompositePermutation, separately from the upload.
        TerrainParallaxUBOData parallax{};
        // VK-1614: whether a world-anchored wetness/snow mask is currently assigned. Drives the
        // TERRAIN_WEATHER_MASK macro (resource-derived, unlike the two content-derived weather flags),
        // so the sampler on set 11 binding 5 is only statically used once it points at a real image.
        bool surfaceMaskAssigned = false;
        bool layerDataDirty = false;
        // VK-1486: set (editor/saver thread) when any material asset changes, so a terrain layer
        // that sources a .vfMat/.vfMatInstance re-resolves. Consumed (render thread) via exchange().
        std::atomic<bool> materialSourceDirty{false};
        float updateUs = 0.0f;
        float streamingUs = 0.0f;
        float buildTileDataUs = 0.0f;
        float uploadTileDataUs = 0.0f;
        TerrainStreamManager::TileDataLoader pendingTileDataLoader;
        TerrainStreamManager::TileRAMEvictor pendingTileRAMEvictor;
        TerrainStreamManager::TileLoadContextProvider pendingTileLoadContextProvider;
    };

    struct WaterState
    {
        std::unique_ptr<render::water::WaterPipeline> pipeline;
        std::unique_ptr<render::water::WaterMeshBuffer> meshBuffer;
        std::vector<render::water::WaterTileGPUData> tileData;
        uint32_t lodTileCounts[render::water::WATER_LOD_COUNT] = {};
        // VK-1607: the 128-instance budget is shared between the ocean grid and the water bodies.
        // Latched so a scene that is permanently over budget logs once, not every frame.
        bool tileBudgetWarned = false;
        render::water::WaterPushConstants cachedPushConstants{};
        // VK-1604: last uploaded set 9 b2 params, kept for debug/inspection.
        render::water::WaterExtendedParams cachedExtendedParams{};
        // VK-1604: hex-tiling settings mirrored for the CPU buoyancy height path so the physics
        // surface matches the rendered one. Written on the render thread in updateWater, read on
        // the physics worker via the injected ocean height sampler.
        bool hexTilingEnabled = false;
        uint32_t hexBandMask = 0x6;
        float hexCellScale = 1.0f;
        float hexBlendContrast = 4.0f;
        bool renderingEnabled = true;
        // VK-1415: layer bit tested against the current view's cullingMask (RTT views can exclude water).
        uint32_t renderLayer = 0;
        // Ocean FFT (multi-band)
        static constexpr uint32_t MAX_OCEAN_BANDS = 3;
        std::array<std::unique_ptr<render::water::OceanFFT>, MAX_OCEAN_BANDS> oceanBands;
        uint32_t activeBandCount = 0;
        bool oceanEnabled = false;

        // Composite descriptor set for multi-band ocean textures (6 bindings)
        vk::DescriptorSetLayout multiBandOceanLayout;
        vk::DescriptorPool multiBandOceanPool;
        vk::DescriptorSet multiBandOceanDescSet;
        bool multiBandDescriptorValid = false;
        // Refraction
        std::unique_ptr<render::water::WaterRefractionResources> refractionResources;
        // Caustics
        std::unique_ptr<render::water::WaterCausticsResources> causticsResources;

        // VK-1605: shore depth field. The GPU texture feeds the vertex shader; the CPU copy feeds
        // getOceanHeightAt, so buoyancy shoals exactly like the rendered surface. Same benign
        // publish pattern as the hex settings above - written on the render thread in updateWater,
        // read on the physics worker through the injected height sampler.
        std::unique_ptr<render::water::WaterShoreDepthResources> shoreDepthResources;
        std::vector<float> shoreDepthData;
        glm::vec2 shoreFieldOrigin{0.0f};
        float shoreFieldWindow = 1.0f;
        uint32_t shoreFieldResolution = 0;
        uint32_t shoreFieldVersion = 0;         // 0 = never baked
        float shoreEdgeFadeStart = 0.88f;

        bool shoalingEnabled = false;
        float shoalingStrength = 1.0f;
        float shoalingGamma = 0.78f;
        float shoalingMinDepth = 0.0f;
        glm::vec3 bandWavelength{0.0f};

        bool shoreWavesEnabled = false;
        ::water::ShoreWaveParams shoreWaveParams{};

        // VK-1606: the interactive ripple patch. Unlike the shore field there is NO CPU mirror here -
        // ripple displacement is deliberately absent from getOceanHeightAt, so a boat does not float
        // on its own wake. rippleOrigin is kept only so updateWater and dispatchWaterRipples agree on
        // the window within a frame (the UBO and the compute push constants must not disagree).
        std::unique_ptr<render::water::WaterRippleSim> rippleSim;
        glm::vec2 rippleOrigin{0.0f};
        float ripplePatchSize = 1.0f;
        bool rippleEnabled = false;

        // VK-1607: enough of this frame's tile layout to answer "what simulation LOD is this world
        // XZ on" without touching the tile array. The vertex shader drops the ripple band at LOD 2
        // and the agitation band at LOD 3, so getOceanHeightAt has to drop the same ones or a
        // floating body bobs on waves that were never drawn under it. Scalars only, written on the
        // render thread in updateWater and read on the physics worker - exactly the publish pattern
        // shoreDepthData above already uses.
        bool lodWorldMode = false;
        float lodTileSize = 1.0f;
        glm::vec2 lodGridOriginXZ{0.0f};   // editor mode: the camera-snapped centre tile's origin
        glm::vec2 lodCameraXZ{0.0f};       // world mode: the camera the tile distances were taken from

        // The exact time value that drove camera.u_Time (and the FFT dispatch) for the frame the
        // shader displaced. Buoyancy must use the same one or the breakers it feels are out of
        // phase with the ones being drawn.
        float lastFrameTime = 0.0f;

        // Timing (microseconds)
        float readbackUs = 0.0f;
        float dispatchUs = 0.0f;
        float updateUs = 0.0f;
        float renderUs = 0.0f;
    };

    struct VegetationState
    {
        // Compute pipeline removed - instances uploaded directly
        std::unique_ptr<render::vegetation::GrassMeshShaderPipeline> grassMeshPipeline;
        std::unique_ptr<render::vegetation::WindSystem> windSystem;

        // Buffer manager for vegetation tile allocations
        std::unique_ptr<render::vegetation::VegetationBufferManager> bufferManager;

        // Stream managers
        std::unique_ptr<render::vegetation::GrassStreamManager> grassStreamManager;

        // Grass instance buffer (GPU-side output from compute pipeline)
        vk::Buffer grassInstanceBuffer;
        core::VulkanAllocation grassInstanceBufferAllocation;
        vk::Buffer grassCounterBuffer;
        core::VulkanAllocation grassCounterBufferAllocation;
        uint32_t grassInstanceCapacity = 0;
        uint32_t currentGrassInstanceCount = 0;

        bool grassRenderingEnabled = true;
        bool grassInitialized = false;

        ::vegetation::GrassRenderConfig grassConfig;

        // Billboard palette: resolved entries
        struct BillboardGPUEntry
        {
            std::string texturePath;
            uint32_t bindlessIndex = 0xFFFFFFFF; // refreshBillboardPalette asks for it every frame
            uint32_t mode = 0;
            float weight = 1.0f;
            float scaleMin = 0.0f;
            float scaleMax = 0.0f;
            bool visible = true;
        };
        std::vector<BillboardGPUEntry> billboardPalette;
        int32_t activeBillboardEntry = -1; // -1 = All (Random), >= 0 = specific entry

        // Palette loader callback (for auto-load on scene load)
        std::function<std::vector<::vegetation::BillboardPaletteEntry>()> billboardPaletteLoader;

        // Instance staging for direct upload, one copy per frame in flight (VK-1905): the copy that the previous frame
        // recorded may not have run yet.
        struct InstanceStaging
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
            vk::DeviceSize capacity = 0;
        };
        std::array<InstanceStaging, core::MAX_FRAMES_IN_FLIGHT> instanceStaging{};
        uint32_t instanceStagingSlot = 0;

        std::vector<vk::Format> cachedColorFormats;
        vk::Format cachedDepthFormat = vk::Format::eUndefined;

        // Track which terrain tiles have vegetation registered
        std::unordered_set<uint64_t> registeredTileKeys;

        // Cached visible tiles for compute dispatch (set during updateVegetationStreaming)
        std::vector<terrain::TerrainTile*> cachedVisibleTiles;

    };

    struct BillboardState
    {
        std::unique_ptr<BillboardBufferManager> bufferManager;
        std::unique_ptr<BillboardMeshShaderPipeline> meshShaderPipeline;
        std::unique_ptr<BillboardStreamManager> streamManager;
        std::vector<BillboardInstanceGPU> instanceList;
        BillboardRenderStats stats;
        bool initialized = false;
    };

    struct LightCullingState
    {
        std::unordered_set<uint32_t> visibleLightIds;
        bool useBVH = false;
        bool useOcclusion = false;
        std::unordered_set<uint32_t> prevFrameOccludedLights;
        bool hasPrevFrameOcclusionData = false;
        uint32_t totalSceneLights = 0;
        uint32_t lightsAfterBVHCull = 0;
        uint32_t lightsAfterHiZCull = 0;
    };

    struct MaterialState
    {
        mesh::MaterialTextureCache* textureCache = nullptr;
        // The materials whose textures were asked for, each with those that have no slot yet: they are asked for again.
        std::unordered_map<std::string, std::vector<core::TextureKey>> registeredMaterials;
        core::RetryTable<std::string> failedMaterials;
        std::unordered_map<std::string, std::shared_ptr<material::MaterialData>> loaded;
        std::unordered_map<std::string, mesh::ExtractedPBRValues> pbrCache;
        material::CallbackId changeCallbackId{};
    };

    struct CullingConfig
    {
        bool frustumCullingEnabled = true;
        bool lodSelectionEnabled = true;
        bool lodCrossfadeEnabled = true;
        bool occlusionCullingEnabled = true;
        bool distanceCullingEnabled = false;
        float categoryDistances[services::CullingCategory::Count] = {1000.0f, 2000.0f, 500.0f, 300.0f, 200.0f, 500.0f, 1000.0f};
        float shadowDistanceMultiplier = 0.5f;
        float globalLodBias = 0.0f;
        bool meshletFrustumCullingEnabled = true;
        bool meshletBackfaceCullingEnabled = true;
        bool meshletOcclusionCullingEnabled = true;
        uint32_t currentViewMode = 0;
    };

    struct CachedCamera
    {
        glm::mat4 view{1.0f};
        glm::mat4 projection{1.0f};
        glm::vec3 position{0.0f};
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
        float time = 0.0f;
    };
}
