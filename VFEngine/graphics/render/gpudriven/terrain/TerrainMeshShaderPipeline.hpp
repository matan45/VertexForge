#pragma once

#include "../../../core/VulkanMemoryManager.hpp"
#include "../../raytracing/RTShadowMaskSet.hpp"
#include <vulkan/vulkan.hpp>
#include <memory>
#include <vector>
#include <array>
#include "../GPUDrivenTypes.hpp"
#include "../RefusalPause.hpp"
#include "TerrainCompositePermutation.hpp"
#include "TerrainDrawCanary.hpp"
#include "TerrainParallaxParams.hpp"
#include "TerrainSurfaceMaskTexture.hpp"

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
}

namespace render::gpudriven
{
    class TerrainMeshBuffer;

    struct TerrainPushConstants
    {
        uint32_t tileCount;
        uint32_t viewMode;
        float screenWidth;
        float screenHeight;
        float lodBias;           // LOD quality bias (1.0 = normal)
        float errorThreshold;    // Screen-space error threshold in pixels
        float terrainTextureScale; // Scale for world-space UV tiling
        float terrainMaxDrawDistSq; // Squared max draw distance for terrain (0 = disabled)
        glm::vec2 brushWorldPos;
        float brushWorldRadius;    // 0.0 = inactive
        float brushFalloff;        // Falloff type (0=constant, 1=linear, 2=smooth, 3=sharp)
        float brushShape;          // Shape (0=circle, 1=square)
        float brushWorldY;         // Brush overlay Y position for cave awareness
        uint32_t hiZMipLevels;     // Mip levels in the Hi-Z pyramid (0 = disabled)
        float _pad3;               // Align mat4 to 16-byte boundary (offset 64)
        glm::mat4 viewProjection; // CPU-precomputed view-projection (matches raycast invViewProjection)
        // Stamp overlay (after mat4, offset 128)
        uint32_t stampWidth;
        uint32_t stampHeight;
        float stampRotation;     // radians
        float _padStamp;
    };

    // Terrain culling bits (same as regular mesh shader bits)
    constexpr uint32_t TERRAIN_CULL_FRUSTUM_BIT = 0x100;
    constexpr uint32_t TERRAIN_CULL_BACKFACE_BIT = 0x200;
    constexpr uint32_t TERRAIN_CULL_OCCLUSION_BIT = 0x800;
    // VK-1807: set for the main view only. The task shader bumps the draw canary's heartbeat under it (a
    // heartbeat that never moves means the task stage did not run or could not reach the stats buffer);
    // the fragment stage reads `viewMode & 0xFF`, so the bit does not reach the debug view modes.
    constexpr uint32_t TERRAIN_MAIN_VIEW_BIT = 0x1000;

    class TerrainMeshShaderPipeline
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;

        std::unique_ptr<core::Shader> terrainShader;
        vk::Pipeline graphicsPipeline;
        vk::PipelineLayout pipelineLayout;
        RefusalPause buildPause; // by time only, always with size 0

        // VK-1614: the surface mask's image, sampler and params UBO live here because this class owns
        // the terrain-data set (set 1), and bindings 5/6 must be written before it is ever bound. Declared after
        // `device` so the reference is bound before this member is constructed.
        TerrainSurfaceMaskTexture surfaceMask{device};

        vk::DescriptorSetLayout terrainDataLayout;
        vk::DescriptorPool terrainDataPool;
        vk::DescriptorSet terrainDataDescriptorSet;

        vk::Buffer tileDataBuffer;
        core::VulkanAllocation tileDataBufferAllocation;
        uint32_t maxTileCount = 4096;
        uint32_t currentTileCount = 0;

        vk::Buffer statsBuffer;
        core::VulkanAllocation statsBufferAllocation;
        // VK-1807: reports a main-view terrain draw that is recorded but never executes.
        TerrainDrawCanary drawCanary;

        // The tiles of the last updateTileData(), written to the buffer by recordUploads().
        std::vector<TerrainTileGPUData> tileData;
        bool tileDataDirty = false;

        vk::DescriptorSetLayout cachedIBLLayout;
        vk::DescriptorSetLayout cachedBindlessLayout;
        vk::DescriptorSetLayout cachedMeshletLayout;
        vk::DescriptorSetLayout cachedVertexLayout;
        vk::DescriptorSetLayout cachedLightDataLayout;
        vk::DescriptorSetLayout cachedClusterGridLayout;
        vk::DescriptorSetLayout cachedCullingOutputLayout;
        vk::DescriptorSetLayout cachedShadowDataLayout;
        vk::DescriptorSetLayout cachedShadowTextureLayout;

        vk::DescriptorSetLayout emptyLayout;
        vk::DescriptorPool emptyDescriptorPool;
        vk::DescriptorSet emptyDescriptorSet5;

        // VK-1209 terrain RVT sample resources (set 5, replacing the empty placeholder when
        // RVT is active). Layout/set/params-UBO always exist (cheap); the pipeline only uses
        // them + compiles the RVT_ENABLED shader path when rvtSampleEnabled is set, so terrain
        // keeps the disabled render/sampling path equivalent with RVT off.
        bool rvtSampleEnabled = false;
        // Which arm of the generated terrain composite this pipeline compiles. Every flag in here
        // is derived from CONTENT (what the loaded terrain material actually uses), not from a
        // render setting, so a project that never uses a feature compiles the token stream it
        // would have compiled before that feature existed and pays nothing for it.
        //
        // TerrainRVTBaker::init is handed this whole struct — never individual flags — because the
        // bake #includes the same generated composite and a mismatch is a page-boundary seam.
        TerrainCompositePermutation compositePermutation{};
        // VK-1577: compile the reflection-probe path into the terrain shader. Terrain shares the
        // set-0 IBL layout with meshes, so this needs no extra descriptor set — but terrain MUST
        // track the mesh path, or a cave floor and the crates standing on it disagree exactly where
        // they touch.
        bool reflectionProbesEnabled = false;
        bool rvtSampleResourcesReady = false;
        vk::DescriptorSetLayout rvtSampleLayout;
        vk::DescriptorPool rvtSamplePool;
        vk::DescriptorSet rvtSampleDescriptorSet;
        vk::Buffer rvtParamsBuffer;
        core::VulkanAllocation rvtParamsAllocation;

        // Caustic descriptor set (Set 12) - owned by WaterCausticsResources
        vk::DescriptorSetLayout cachedCausticLayout;
        vk::DescriptorSet causticDescriptorSet;
        bool causticEnabled = false;

        // RT shadow mask descriptor set (Set 12, when caustics not active)
        vk::DescriptorSetLayout rtShadowMaskLayout;
        vk::DescriptorSet rtShadowMaskDescriptorSet;
        bool rtShadowEnabled = false;
        bool pipelineHasSet12 = false;  // True when the active pipeline layout includes set 12

        // Per-spot-light RT shadow mask array (VK-1175). The producer descriptor set is copied into
        // the shared RT mask set (set 13, binding 1) — see rtMaskSet below.
        vk::DescriptorSetLayout rtSpotShadowMaskLayout;
        vk::DescriptorSet rtSpotShadowMaskDescriptorSet;
        bool rtSpotShadowEnabled = false;

        // Per-point-light RT shadow mask array (VK-1176). Copied into the shared set (binding 2).
        vk::DescriptorSetLayout rtPointShadowMaskLayout;
        vk::DescriptorSet rtPointShadowMaskDescriptorSet;
        bool rtPointShadowEnabled = false;

        // Shared RT shadow mask set bound at set 13 (directional binding 0, spot 1, point 2). The
        // three producer descriptor sets above are copied into it, freeing sets 15/16 (<=14 sets).
        std::unique_ptr<raytracing::RTShadowMaskSet> rtMaskSet;
        bool rtMaskBound = false;
        // VK-1398: per-image-slot dirty flags. updateRT*ShadowMaskDescriptor caches the producer and
        // marks slots dirty; ensureRTMaskSlot() copies into the slot for the image being recorded.
        std::array<bool, core::MAX_SWAPCHAIN_IMAGES> rtMaskSlotDirty{};
        void markAllRTMaskSlotsDirty() { rtMaskSlotDirty.fill(true); }

        // Plugin world-space mask (terrain-data set, set 1, bindings 3/4 — sampler + params UBO).
        // The bindings always exist in terrainDataLayout; the WORLD_MASK_ENABLED macro
        // (and thus the shader cost) is only compiled in once a mask is bound.
        bool worldMaskEnabled = false;

        // VK-1614 local weather. Three LIVE-ONLY macros: everything they gate runs after the
        // RVT-resolve / live-composite join, so none of them belongs in TerrainCompositePermutation
        // and none of them can change a byte the RVT bake writes. That is what lets the caller skip
        // the baker teardown + full page invalidation when one of these toggles.
        //   surfaceMask      resource-derived: a mask asset is assigned (sampler + params UBO on 5/6)
        //   weatherResponse  content-derived: some layer authored porosity / snow retention
        //   puddles          content-derived: the material asked for standing water
        bool surfaceMaskEnabled = false;
        bool weatherResponseEnabled = false;
        bool puddlesEnabled = false;
        // VK-1625 POM-lite, a fourth live-only macro on the same terms. It gates code that runs
        // BEFORE the RVT-resolve join rather than after — the offset it produces steers both sampling
        // paths — but the conclusion is identical: the bake shader never sees it, so terrain_rvt_bake
        // still writes exactly what it wrote before (measured: all 16 arms byte-identical), and no
        // resident page is invalidated when an artist drags the depth slider.
        bool parallaxEnabled = false;

        // Weight map + layer info descriptor (set 11 of the main pass since VK-1807; set 0 of the RVT bake)
        vk::DescriptorSetLayout weightMapLayout;
        vk::DescriptorPool weightMapPool;
        vk::DescriptorSet weightMapDescriptorSet;

        // Terrain layer info buffer (weight-map set, binding 1). layerInfo always holds every layer slot.
        vk::Buffer terrainLayerBuffer;
        core::VulkanAllocation terrainLayerBufferAllocation;
        std::vector<TerrainLayerGPUData> layerInfo;
        bool layerInfoDirty = false;

        // VK-1611 material-global anti-tiling scalars (weight-map set, binding 2 — the one set the RVT
        // bake pipeline also binds, so the shared generated composite reads the same values in
        // the baked and live paths).
        vk::Buffer terrainAntiTilingBuffer;
        core::VulkanAllocation terrainAntiTilingBufferAllocation;
        TerrainAntiTilingGPUData antiTiling{};
        bool antiTilingDirty = false;

        // Shared descriptor sets (owned elsewhere)
        vk::DescriptorSet iblDescriptorSet;
        vk::DescriptorSet bindlessDescriptorSet;
        vk::DescriptorSet lightDataDescriptorSet;
        vk::DescriptorSet clusterGridDescriptorSet;
        vk::DescriptorSet cullingOutputDescriptorSet;
        vk::DescriptorSet shadowDataDescriptorSet;
        vk::DescriptorSet shadowTextureDescriptorSet;

        // Terrain-specific descriptor sets (owned by this pipeline)
        vk::DescriptorPool terrainBufferPool;
        vk::DescriptorSet terrainMeshletDescriptorSet;
        vk::DescriptorSet terrainVertexDescriptorSet;

        bool initialized = false;
        bool wireframeMode = false;

        glm::vec2 brushWorldPos{0.0f};
        float brushWorldY = 0.0f;
        float brushWorldRadius = 0.0f;
        float brushFalloff = 0.0f;
        float brushShape = 0.0f;
        float terrainMaxDrawDistSq = 0.0f;
        glm::mat4 viewProjection{1.0f};

        // VK-1625 parallax params UBO (terrain-data set, binding 7). Owned here rather than by a helper class
        // because, unlike the weather block, it has no image and no dummy to manage — the height it
        // marches comes from the layer ORM textures the composite already binds, so the whole feature
        // is one 32-byte buffer.
        vk::Buffer parallaxParamsBuffer;
        core::VulkanAllocation parallaxParamsAllocation;
        TerrainParallaxUBOData parallaxParams{};
        bool parallaxDirty = false;

        // Stamp overlay
        vk::Buffer stampDummyBuffer;
        core::VulkanAllocation stampDummyAllocation;
        vk::Buffer stampOverlayBuffer;
        uint32_t stampOverlayWidth = 0;
        uint32_t stampOverlayHeight = 0;
        float stampOverlayRotation = 0.0f;
        bool stampOverlayDirty = false;

    public:
        explicit TerrainMeshShaderPipeline(core::Device& device, core::SwapChain& swapChain);
        ~TerrainMeshShaderPipeline();

        TerrainMeshShaderPipeline(const TerrainMeshShaderPipeline&) = delete;
        TerrainMeshShaderPipeline& operator=(const TerrainMeshShaderPipeline&) = delete;

        void init(vk::DescriptorSetLayout iblLayout,
                  vk::DescriptorSetLayout bindlessTextureLayout,
                  vk::DescriptorSetLayout meshletDataLayout,
                  vk::DescriptorSetLayout vertexDataLayout,
                  vk::DescriptorSetLayout lightDataLayout,
                  vk::DescriptorSetLayout clusterGridLayout,
                  vk::DescriptorSetLayout cullingOutputLayout,
                  vk::DescriptorSetLayout shadowDataLayout,
                  vk::DescriptorSetLayout shadowTextureLayout,
                  const std::vector<vk::Format>& colorFormats, vk::Format depthFormat);

        void cleanup();
        void recreate(vk::DescriptorSetLayout iblLayout,
                      vk::DescriptorSetLayout bindlessTextureLayout,
                      vk::DescriptorSetLayout meshletDataLayout,
                      vk::DescriptorSetLayout vertexDataLayout,
                      vk::DescriptorSetLayout lightDataLayout,
                      vk::DescriptorSetLayout clusterGridLayout,
                      vk::DescriptorSetLayout cullingOutputLayout,
                      vk::DescriptorSetLayout shadowDataLayout,
                      vk::DescriptorSetLayout shadowTextureLayout,
                      const std::vector<vk::Format>& colorFormats, vk::Format depthFormat);

        // Every frame. Builds the pipeline again when the GPU refused it, or the terrain would stay invisible until the
        // next change that calls recreate(). Needs neither the shader compiler nor a wait for the device.
        void retryRefusedBuild(const std::vector<vk::Format>& colorFormats, vk::Format depthFormat);

        void setWireframeMode(bool enabled) { wireframeMode = enabled; }

        void updateTileData(const std::vector<TerrainTileGPUData>& tiles);

        void updateTerrainBufferDescriptors(TerrainMeshBuffer& terrainBuffer);
        void updateHiZDescriptor(vk::ImageView hiZView, vk::Sampler hiZSampler);

        // VK-1620: `heightFieldBuffer` may be null when the world-height plane is off — binding 3
        // then takes the weight-map buffer as a bound-but-unread stand-in.
        void updateWeightMapDescriptor(vk::Buffer weightMapBuffer, vk::Buffer heightFieldBuffer);

        void updateTerrainLayerInfo(const std::vector<TerrainLayerGPUData>& layers);
        // VK-1611. Changes only when a terrain material is (re)loaded.
        void updateTerrainAntiTiling(const TerrainAntiTilingGPUData& params);
        // Writes what the update functions above, setParallaxParams and the surface mask changed. Outside a render
        // pass, before the first terrain pass of the frame.
        void recordUploads(vk::CommandBuffer cmd);

        void updateSharedDescriptors(vk::DescriptorSet iblDescSet,
                                     vk::DescriptorSet bindlessDescSet,
                                     vk::DescriptorSet lightDataDescSet,
                                     vk::DescriptorSet clusterGridDescSet,
                                     vk::DescriptorSet cullingOutputDescSet,
                                     vk::DescriptorSet shadowDataDescSet,
                                     vk::DescriptorSet shadowTextureDescSet);

        void setRTShadowMaskLayout(vk::DescriptorSetLayout layout) { rtShadowMaskLayout = layout; rtShadowEnabled = true; }
        // VK-1398: cache producers only; copyInto the ringed set happens lazily in ensureRTMaskSlot().
        void updateRTShadowMaskDescriptor(vk::DescriptorSet descSet)
        {
            if (rtShadowMaskDescriptorSet != descSet) { rtShadowMaskDescriptorSet = descSet; markAllRTMaskSlotsDirty(); }
        }

        void setRTSpotShadowMaskLayout(vk::DescriptorSetLayout layout) { rtSpotShadowMaskLayout = layout; rtSpotShadowEnabled = true; }
        void updateRTSpotShadowMaskDescriptor(vk::DescriptorSet descSet)
        {
            if (rtSpotShadowMaskDescriptorSet != descSet) { rtSpotShadowMaskDescriptorSet = descSet; markAllRTMaskSlotsDirty(); }
        }
        void setRTPointShadowMaskLayout(vk::DescriptorSetLayout layout) { rtPointShadowMaskLayout = layout; rtPointShadowEnabled = true; }
        void updateRTPointShadowMaskDescriptor(vk::DescriptorSet descSet)
        {
            if (rtPointShadowMaskDescriptorSet != descSet) { rtPointShadowMaskDescriptorSet = descSet; markAllRTMaskSlotsDirty(); }
        }

        // Lazily populates the ring slot for imageIndex from the cached producers (only when dirty).
        void ensureRTMaskSlot(uint32_t imageIndex);

        // Plugin world mask: enables the WORLD_MASK_ENABLED macro on the next (re)create
        // and writes the sampler + params UBO into the terrain-data set, bindings 3/4.
        void setWorldMaskEnabled(bool enabled) { worldMaskEnabled = enabled; }
        bool isWorldMaskEnabled() const { return worldMaskEnabled; }

        // VK-1209: enable the RVT sample path (set 5 + RVT_ENABLED macro). Takes effect on the
        // next (re)create. updateRVTSampleResources writes the page table / atlases / feedback /
        // params UBO into the set-5 descriptor (params = 64-byte RVTParams blob built by the caller).
        // Finding #15: the set-5 descriptor is allocated lazily on the first enable after init (runtime
        // toggle goes through recreate(), not init()), so a build that never enables RVT never allocates it.
        void setRVTSampleEnabled(bool enabled)
        {
            if (rvtSampleEnabled == enabled)
                return;
            rvtSampleEnabled = enabled;
            rvtSampleResourcesReady = false;
            if (enabled && initialized && !rvtSampleDescriptorSet)
                createRVTSampleDescriptor();
        }
        bool isRVTSampleEnabled() const { return rvtSampleEnabled; }
        void setDetailMapsEnabled(bool enabled)
        {
            if (compositePermutation.detailMaps == enabled)
                return;
            compositePermutation.detailMaps = enabled;
            if (rvtSampleEnabled)
                rvtSampleResourcesReady = false;
        }
        bool areDetailMapsEnabled() const { return compositePermutation.detailMaps; }
        // VK-1609: compile the height-blend arm of the generated terrain composite into the shader.
        // Returns true when the flag actually changed, so the caller knows a pipeline recreate is
        // required (the macro is baked into the compiled shader).
        bool setHeightBlendEnabled(bool enabled)
        {
            if (compositePermutation.heightBlend == enabled)
                return false;
            compositePermutation.heightBlend = enabled;
            return true;
        }
        bool isHeightBlendEnabled() const { return compositePermutation.heightBlend; }
        // VK-1611: compile the second, larger-scale albedo tap. Behind a macro rather than a
        // uniform because it costs a texture fetch per layer, not ALU — MicroSplat's equivalent is
        // documented as taking a worked example from 100 to 196 samples per pixel.
        bool setDistanceRescaleEnabled(bool enabled)
        {
            if (compositePermutation.distanceRescale == enabled)
                return false;
            compositePermutation.distanceRescale = enabled;
            return true;
        }
        bool isDistanceRescaleEnabled() const { return compositePermutation.distanceRescale; }
        // VK-1612: compile the hex stochastic-sampling arm.
        bool setHexTilingEnabled(bool enabled)
        {
            if (compositePermutation.hexTiling == enabled)
                return false;
            compositePermutation.hexTiling = enabled;
            return true;
        }
        bool isHexTilingEnabled() const { return compositePermutation.hexTiling; }
        // VK-1611: compile the macro-variation tail. Pure ALU, but a measured 4032 bytes of SPIR-V
        // per shader, so it is gated rather than left to a runtime strength of 0.
        bool setMacroVariationEnabled(bool enabled)
        {
            if (compositePermutation.macroVariation == enabled)
                return false;
            compositePermutation.macroVariation = enabled;
            return true;
        }
        bool isMacroVariationEnabled() const { return compositePermutation.macroVariation; }
        // The ONLY way callers should build TerrainRVTBaker::init's permutation argument: passing
        // the whole struct is what makes "the bake and the live pipeline compile the same arm" a
        // property of the type rather than of remembering to update two call sites.
        const TerrainCompositePermutation& getCompositePermutation() const { return compositePermutation; }
        // VK-1577: returns true when the flag actually changed, so the caller knows a pipeline
        // recreate is required (the macro is baked into the compiled shader).
        bool setReflectionProbesEnabled(bool enabled)
        {
            if (reflectionProbesEnabled == enabled)
                return false;
            reflectionProbesEnabled = enabled;
            return true;
        }
        bool areReflectionProbesEnabled() const { return reflectionProbesEnabled; }
        bool areRVTSampleResourcesReady() const { return rvtSampleResourcesReady; }
        void invalidateRVTSampleResources() { rvtSampleResourcesReady = false; }
        void updateRVTSampleResources(vk::Buffer pageTableBuffer, vk::ImageView albedoView,
                                      vk::ImageView ormView, vk::ImageView normalView,
                                      vk::ImageView emissionView, vk::Sampler sampler,
                                      vk::Buffer feedbackBuffer, const void* params, vk::DeviceSize paramsSize);
        void updateWorldMaskResources(vk::ImageView maskView, vk::Sampler maskSampler,
                                      vk::Buffer paramsBuffer, vk::DeviceSize paramsSize);
        // VK-1614: terrain-data set bindings 5/6. Unlike the world mask above this is written EAGERLY at set
        // creation (with the owner's 1x1 dummy) and rewritten on every resource change, because the
        // layout has eUpdateAfterBind but not ePartiallyBound.
        void updateSurfaceMaskResources(vk::ImageView maskView, vk::Sampler maskSampler,
                                        vk::Buffer paramsBuffer, vk::DeviceSize paramsSize);

        // VK-1614 live-only permutation flags. Each returns true when the flag actually changed, so
        // the caller knows a pipeline recreate is required — but NOT an RVT re-bake, because none of
        // these macros reaches the bake shader.
        bool setSurfaceMaskEnabled(bool enabled)
        {
            if (surfaceMaskEnabled == enabled)
                return false;
            surfaceMaskEnabled = enabled;
            return true;
        }
        bool isSurfaceMaskEnabled() const { return surfaceMaskEnabled; }
        bool setWeatherResponseEnabled(bool enabled)
        {
            if (weatherResponseEnabled == enabled)
                return false;
            weatherResponseEnabled = enabled;
            return true;
        }
        bool isWeatherResponseEnabled() const { return weatherResponseEnabled; }
        bool setPuddlesEnabled(bool enabled)
        {
            if (puddlesEnabled == enabled)
                return false;
            puddlesEnabled = enabled;
            return true;
        }
        bool arePuddlesEnabled() const { return puddlesEnabled; }
        bool setParallaxEnabled(bool enabled)
        {
            if (parallaxEnabled == enabled)
                return false;
            parallaxEnabled = enabled;
            return true;
        }
        bool isParallaxEnabled() const { return parallaxEnabled; }

        // VK-1625 - keeps the resolved parallax scalars for the terrain-data set, binding 7; recordUploads() writes
        // them when they changed. Cheap enough to call every frame. The descriptor itself never needs rewriting — the
        // buffer is created once and written eagerly at set creation, which this layout requires
        // (createUpdateAfterBindLayout sets only eUpdateAfterBind, never ePartiallyBound, so a statically-used
        // binding must always hold a valid descriptor).
        void setParallaxParams(const TerrainParallaxUBOData& params);

        // VK-1614 surface-mask resource access. The pipeline owns the texture (it owns the terrain-data set), so
        // the renderer drives it through here rather than holding a second reference.
        TerrainSurfaceMaskTexture& getSurfaceMask() { return surfaceMask; }
        // Rewrites bindings 5/6 if — and only if — the owner reports a resource change. Cheap to call
        // every frame.
        void syncSurfaceMaskDescriptor()
        {
            if (!surfaceMask.consumeDescriptorDirty()) return;
            updateSurfaceMaskResources(surfaceMask.getImageView(), surfaceMask.getSampler(),
                                       surfaceMask.getParamsBuffer(), surfaceMask.getParamsSize());
        }

        void dispatch(vk::CommandBuffer cmd,
                      uint32_t imageIndex,
                      uint32_t viewMode,
                      float screenWidth,
                      float screenHeight,
                      float lodBias = 1.0f,
                      float errorThreshold = 2.0f,
                      float textureScale = 0.1f);

        // VK-1809: clears the per-frame counters, every byte before mainViewHeartbeat. Record it outside any
        // render pass, before the frame's first terrain draw. The VK-1807 heartbeat is never cleared.
        void resetStats(vk::CommandBuffer cmd);

        // VK-1813: the counters buffer, copied into the culling stats readback after the main scene pass. The
        // CPU reads only the VK-1807 heartbeat from it (dispatch), never the counters.
        vk::Buffer getStatsBuffer() const { return statsBuffer; }

        const TerrainDrawCanary& getDrawCanary() const { return drawCanary; }

        vk::DescriptorSetLayout getTerrainDataLayout() const { return terrainDataLayout; }
        vk::DescriptorSet getTerrainDataDescriptorSet() const { return terrainDataDescriptorSet; }
        // VK-1209: exposed for the RVT baker (set 0 = weightmap+layers).
        vk::DescriptorSetLayout getWeightMapLayout() const { return weightMapLayout; }
        vk::DescriptorSet getWeightMapDescriptorSet() const { return weightMapDescriptorSet; }
        vk::DescriptorSet getTerrainMeshletDescriptorSet() const { return terrainMeshletDescriptorSet; }
        vk::DescriptorSet getTerrainVertexDescriptorSet() const { return terrainVertexDescriptorSet; }
        vk::DescriptorSetLayout getCachedMeshletLayout() const { return cachedMeshletLayout; }
        vk::DescriptorSetLayout getCachedVertexLayout() const { return cachedVertexLayout; }
        uint32_t getCurrentTileCount() const { return currentTileCount; }

        void setFrustumCullingEnabled(bool enabled) { frustumCullingEnabled = enabled; }
        void setMeshletCullingEnabled(bool enabled) { meshletCullingEnabled = enabled; }
        void setMeshletOcclusionCullingEnabled(bool enabled) { meshletOcclusionCullingEnabled = enabled; }
        void setHiZMipLevels(uint32_t levels) { hiZMipLevels = levels; }
        void setTerrainMaxDrawDistSq(float distSq) { terrainMaxDrawDistSq = distSq; }
        void setBrushOverlay(const glm::vec3& worldPos, float worldRadius, float falloff, float shape)
        {
            brushWorldPos = glm::vec2(worldPos.x, worldPos.z);
            brushWorldY = worldPos.y;
            brushWorldRadius = worldRadius;
            brushFalloff = falloff;
            brushShape = shape;
        }

        void setStampOverlay(vk::Buffer buffer, uint32_t width, uint32_t height, float rotation)
        {
            stampOverlayBuffer = buffer;
            stampOverlayWidth = width;
            stampOverlayHeight = height;
            stampOverlayRotation = rotation;
            stampOverlayDirty = true;
        }

        void clearStampOverlay()
        {
            stampOverlayBuffer = nullptr;
            stampOverlayWidth = 0;
            stampOverlayHeight = 0;
            stampOverlayRotation = 0.0f;
            stampOverlayDirty = true;
        }

        void setStampRotation(float rotation)
        {
            stampOverlayRotation = rotation;
        }

        void setViewProjection(const glm::mat4& viewProj)
        {
            viewProjection = viewProj;
        }

        const glm::mat4& getViewProjection() const { return viewProjection; }

        // Caustic integration (Set 12)
        void setCausticEnabled(bool enabled, vk::DescriptorSetLayout layout = nullptr)
        {
            causticEnabled = enabled;
            cachedCausticLayout = layout;
        }
        bool isCausticEnabled() const { return causticEnabled; }
        void updateCausticDescriptor(vk::DescriptorSet causticDescSet)
        {
            causticDescriptorSet = causticDescSet;
            if (!causticDescSet)
                causticEnabled = false;
        }
        vk::DescriptorSet getCausticDescriptorSet() const { return causticDescriptorSet; }

    private:
        bool frustumCullingEnabled = true;
        bool meshletCullingEnabled = true;
        bool meshletOcclusionCullingEnabled = false;
        uint32_t hiZMipLevels = 0;

        void createEmptyDescriptorSet();
        void createRVTSampleDescriptor();
        void createWeightMapDescriptor();
        void createTerrainLayerBuffer();
        void createTerrainAntiTilingBuffer();
        void createTileDataBuffer();
        void createStatsBuffer();
        void createTerrainDataDescriptor();
        void createTerrainGraphicsPipeline(vk::DescriptorSetLayout iblLayout,
                                           vk::DescriptorSetLayout bindlessTextureLayout,
                                           vk::DescriptorSetLayout meshletDataLayout,
                                           vk::DescriptorSetLayout vertexDataLayout,
                                           vk::DescriptorSetLayout lightDataLayout,
                                           vk::DescriptorSetLayout clusterGridLayout,
                                           vk::DescriptorSetLayout cullingOutputLayout,
                                           vk::DescriptorSetLayout shadowDataLayout,
                                           vk::DescriptorSetLayout shadowTextureLayout,
                                           const std::vector<vk::Format>& colorFormats, vk::Format depthFormat);
        // The last step: uses the shaders and the layout that createTerrainGraphicsPipeline made.
        void buildGraphicsPipeline(const std::vector<vk::Format>& colorFormats, vk::Format depthFormat);
        bool loadTerrainShaders();
        // True when any RT shadow type is online and bound to the shared set 13. Kept in one place so
        // the shader-macro path (loadTerrainShaders) and the pipeline-layout path stay in lockstep.
        bool anyRTMaskActive() const
        {
            return (rtShadowEnabled && rtShadowMaskLayout) ||
                   (rtSpotShadowEnabled && rtSpotShadowMaskLayout) ||
                   (rtPointShadowEnabled && rtPointShadowMaskLayout);
        }
        void cleanupDescriptorResources();
        bool validateDescriptorsForDispatch() const;
        void bindDescriptorSetsInBatches(vk::CommandBuffer cmd,
                                         const vk::DescriptorSet* sets, uint32_t count) const;
        TerrainPushConstants buildTerrainPushConstants(uint32_t viewMode, float screenWidth, float screenHeight,
                                                       float lodBias, float errorThreshold, float textureScale) const;
    };
}
