#pragma once
#include <glm/glm.hpp>
#include <array>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <optional>
#include <functional>
#include <span>
#include "types/CameraTypes.hpp"
#include "types/RenderSettings.hpp"
#include "stats/FrameDrawStats.hpp" // render::DrawCategory / FrameDrawStats::kCount
#include "../../data/EntityHandle.hpp"
#include "../../data/ViewportReadbackTypes.hpp"

namespace services {

    using types::CameraId;
    using types::MAIN_CAMERA_ID;

    struct MeshBounds {
        glm::vec3 min{0.0f};
        glm::vec3 max{0.0f};
    };

    struct CameraCullingStats {
        CameraId cameraId = 0;
        bool isActive = false;
        bool frustumReady = false;
        bool bvhBuilt = false;
        uint32_t totalMeshEntities = 0;
    };

    struct GPUDrivenDebugStats {
        bool enabled = false;
        bool frustumCullingEnabled = true;
        bool occlusionCullingEnabled = true;
        bool lodSelectionEnabled = false;
        uint32_t hiZMipLevels = 0;

        uint32_t totalObjects = 0;
        uint32_t totalInstances = 0; // VK-1579: instanced transforms (foliage/vegetation/mesh), bounded by MAX_GPU_INSTANCES
        uint32_t visibleObjects = 0;
        uint32_t culledByFrustum = 0;
        uint32_t culledByOcclusion = 0;
        uint32_t culledByDistance = 0;

        uint32_t objectsLOD0 = 0;
        uint32_t objectsLOD1 = 0;
        uint32_t objectsLOD2 = 0;
        uint32_t objectsLOD3 = 0;

        uint32_t mergedVertexCount = 0;
        uint32_t mergedIndexCount = 0;
        uint32_t registeredMeshCount = 0;
        uint32_t registeredTextureCount = 0;

        uint32_t batchCount = 0;
        uint32_t commandsPerBatch = 0;
        uint32_t totalCapacity = 0;
        uint32_t drawCalls = 0;

        uint64_t drawCommandBufferSize = 0;
        uint64_t drawCountBufferSize = 0;
        uint64_t perDrawDataBufferSize = 0;
        uint64_t totalMemoryUsage = 0;

        bool meshletFrustumCullingEnabled = false;
        bool meshletBackfaceCullingEnabled = false;
        bool meshletOcclusionCullingEnabled = false;
        uint32_t totalMeshlets = 0;
        uint32_t meshletsCulledByFrustum = 0;
        uint32_t meshletsCulledByBackface = 0;
        uint32_t meshletsCulledByOcclusion = 0;
        uint32_t visibleMeshlets = 0;

        bool bvhLightCullingEnabled = false;
        bool hiZLightOcclusionEnabled = false;
        uint32_t totalLights = 0;
        uint32_t lightsAfterBVHCull = 0;
        uint32_t lightsAfterHiZCull = 0;
        uint32_t lightsCulledByBVH = 0;
        uint32_t lightsCulledByHiZ = 0;
    };

    struct TerrainDebugStats {
        float updateTerrainUs = 0.0f;
        float streamingUs = 0.0f;
        float buildTileDataUs = 0.0f;
        float uploadTileDataUs = 0.0f;

        uint32_t totalTiles = 0;
        uint32_t culledTiles = 0;
        uint32_t totalMeshlets = 0;
        uint32_t culledMeshlets = 0;
        uint32_t culledByOcclusion = 0;
        uint32_t visibleMeshlets = 0;
        uint32_t lodCount0 = 0;
        uint32_t lodCount1 = 0;
        uint32_t lodCount2 = 0;
        uint32_t lodCount3 = 0;
        uint32_t lodCount4 = 0;
        uint32_t lodCount5 = 0;

        uint32_t tilesLoaded = 0;
        uint32_t tilesStreaming = 0;
        uint32_t fallbackTiles = 0;
        uint32_t fullDetailTiles = 0;
        uint32_t uploadsThisFrame = 0;
        size_t memoryUsedBytes = 0;
        size_t memoryBudgetBytes = 0;
        size_t bytesUploadedThisFrame = 0;
    };

    // VK-1816: the VK-1807 draw canary. A type of its own: a field in TerrainDebugStats would change an
    // SDK-exported layout.
    struct TerrainDrawHealth {
        bool available = false;            // a terrain pipeline exists
        uint32_t mainViewHeartbeat = 0;    // moves with every executed main-view terrain draw
        uint32_t silentDispatches = 0;     // draws recorded since it last moved; stops at the limit
        uint32_t silentDispatchLimit = 0;
        bool alarm = false;
    };

    struct TextureStreamDebugStats {
        uint32_t totalRegistered = 0;
        uint32_t fullyLoaded = 0;
        uint32_t partiallyLoaded = 0;
        uint32_t pendingReads = 0;
        uint32_t pendingUploads = 0;
        uint32_t uploadsThisFrame = 0;
        size_t bytesUploadedThisFrame = 0;
        size_t vramUsedBytes = 0;
        size_t vramBudgetBytes = 0;
        uint32_t evictionsThisFrame = 0;
    };

    struct WaterDebugStats {
        float readbackUs = 0.0f;
        float dispatchUs = 0.0f;
        float updateUs = 0.0f;
        float renderUs = 0.0f;
    };

    struct CullingDebugStats {
        std::vector<CameraCullingStats> cameraStats;
        CameraId activeCameraId = 0;

        size_t staticBvhEntityCount = 0;
        size_t dynamicBvhEntityCount = 0;
        size_t staticBvhNodeCount = 0;
        size_t dynamicBvhNodeCount = 0;

        size_t staticLightBvhCount = 0;
        size_t dynamicLightBvhCount = 0;
        size_t staticLightBvhNodeCount = 0;
        size_t dynamicLightBvhNodeCount = 0;

        GPUDrivenDebugStats gpuDriven;
        TerrainDebugStats terrain;
        WaterDebugStats water;
        TextureStreamDebugStats textureStream;

        // Total CPU-recorded draw commands across runtime/viewport passes last frame
        // (VK-1368). Editor-only passes (ImGui, debug gizmos, previews, IBL bake) excluded.
        uint32_t totalDrawCalls = 0;

        // Per-category breakdown of totalDrawCalls (VK-1370); index by render::DrawCategory.
        // Sums exactly to totalDrawCalls. Same exclusions as above.
        std::array<uint32_t, render::FrameDrawStats::kCount> drawCallsByCategory = {};
    };

    struct PerLightShadowInfo
    {
        uint32_t entityId = 0;
        uint32_t type = 0; // 0=dir, 1=spot, 2=point
        uint32_t pagesAllocated = 0;
        uint32_t pagesDirty = 0;
        uint32_t pagesCached = 0;
    };

    struct ShadowStats {
        uint32_t atlasWidth = 0;
        uint32_t atlasHeight = 0;
        float atlasUtilization = 0.0f;
        uint32_t activeShadowCasters = 0;
        uint32_t activeShadowViews = 0;
        uint32_t pointLightCount = 0;
        uint32_t spotLightCount = 0;
        uint32_t pointResolution = 512;

        // Shadow cache stats for static lights
        uint32_t totalStaticLights = 0;
        uint32_t renderedThisFrame = 0;

        // Page-level cache stats
        uint32_t totalPages = 0;
        uint32_t renderedPages = 0;
        uint32_t cachedPages = 0;

        // Dual-layer shadow stats
        uint32_t staticPagesRendered = 0;
        uint32_t dynamicPagesRendered = 0;
        uint32_t tileCopiesThisFrame = 0;
        uint32_t dynamicTilesAllocated = 0;

        // Pages the shadow system handed out, took back and still waits for since the last beginFrame, which runs
        // per view. 0 while shadows are off.
        uint32_t pagesAllocatedThisFrame = 0;
        uint32_t pagesEvictedThisFrame = 0;
        uint32_t pendingPages = 0;

        // Per-light details
        std::vector<PerLightShadowInfo> perLightInfo;
    };

    struct GPUPipelineStatus {
        bool asyncComputeEnabled = false;
        bool parallelShadowRecording = false;
        bool parallelSceneRecording = false;
        uint32_t asyncComputeQueueFamily = 0;
        float shadowRecordingUs = 0.0f;
        uint32_t shadowTileCount = 0;
        uint32_t shadowThreadsUsed = 0;
        float sceneRecordingUs = 0.0f;
        uint32_t sceneSecondaryCount = 0;
        uint32_t workerThreadCount = 0;
    };

    class IOffScreenProvider {
    public:
        virtual ~IOffScreenProvider() = default;

        virtual void* render() = 0;
        virtual void* render(const std::function<void()>& preRenderCallback) = 0;

        // The ImGui texture of the last rendered frame. Null before the first one, and from the moment the render
        // targets were recreated until the next one: ask every frame and keep no copy (VK-1983).
        virtual void* getRenderedTexture() const = 0;

        // VK-1651: CPU readback of the final viewport image. Both are thread-safe. The
        // request is recorded after settleFrames more renders and completes once that
        // frame's fence is waited; take() then hands the pixels over once per ticket.
        virtual uint64_t requestViewportReadback(uint32_t settleFrames) = 0;
        virtual ViewportReadbackResult takeViewportReadback(uint64_t ticket) = 0;

        virtual void iblSet(std::string_view iblPath) = 0;
        virtual void iblSetCameraMatrices(const glm::mat4& view, const glm::mat4& projection) = 0;
        virtual void iblSetParams(float intensity, float rotationDeg, const glm::vec3& tint) = 0; // VK-1574
        virtual void iblRemove() = 0;

        virtual std::string meshLoad(std::string_view meshPath) = 0;
        virtual void meshUnload(const std::string& meshId) = 0;
        virtual void meshUpdateCamera(CameraId cameraId, const glm::mat4& view, const glm::mat4& projection,
                                       const glm::vec3& cameraPos, float time = 0.0f) = 0;
        virtual bool isMeshLoaded(const std::string& meshPath) const = 0;
        virtual std::vector<std::string> getLoadedMeshes() const = 0;
        virtual void prepareCameras() = 0;
        virtual std::optional<MeshBounds> getMeshBoundingBox(const std::string& meshPath) const = 0;
        virtual void prepareFrameMeshes() = 0;

        virtual void removeCamera(CameraId id) = 0;
        virtual void prepareFrameCameraFrustums() = 0;
        virtual void prepareFrameAudioSpheres() = 0;
        virtual void prepareFrameLightGizmos() = 0;

        virtual void prepareFrameBillboards() = 0;
        virtual void prepareFrameText() = 0;
        virtual void setFontFallbackChain(std::span<const std::string> fontPaths) = 0;
        // VK-1638: drop the render-side atlas for a reimported .vfFont so the next frame
        // reloads it. Without this the viewport keeps drawing the pre-reimport glyphs
        // until the editor restarts. Safe to call from any thread.
        virtual void invalidateFont(const std::string& fontPath) = 0;
        virtual void prepareSceneData() = 0;
        virtual void setShowBillboardIcons(bool show) = 0;
        virtual bool getShowBillboardIcons() const = 0;
        virtual bool loadBillboardAtlas(const std::string& atlasPath) = 0;

        virtual CullingDebugStats getCullingStats() const = 0;

        virtual void applyShadowSettings(const types::RenderSettings& settings) = 0;
        virtual ShadowStats getShadowStats() const = 0;
        virtual types::RTShadowStats getRTShadowStats() const = 0;
        virtual GPUPipelineStatus getGPUPipelineStatus() const = 0;

        virtual void setPlayMode(bool playMode) = 0;
        virtual void waitForIdle() = 0;

        virtual void setShowDebugRendering(bool show) = 0;
        virtual bool getShowDebugRendering() const = 0;

        virtual void setShowGrid(bool show) = 0;
        virtual bool getShowGrid() const = 0;
        virtual void prepareGrid() = 0;

        virtual void setShowPhysicsDebug(bool show) = 0;
        virtual bool getShowPhysicsDebug() const = 0;
        virtual void prepareFramePhysicsColliders() = 0;

        // VK-1490: per-frame push of the editor selection for the silhouette
        // outline passes. An empty list clears the highlight (deselection,
        // scene replacement, play mode).
        virtual void prepareFrameSelectionOutline(const std::vector<EntityHandle>& selectedEntities) = 0;

        virtual void setViewMode(uint32_t mode) = 0;
        virtual uint32_t getViewMode() const = 0;

        virtual void setShowClusterDebug(bool show) = 0;
        virtual bool getShowClusterDebug() const = 0;
        virtual void prepareFrameClusterDebug() = 0;

        virtual void setShowShadowDebug(bool show) = 0;
        virtual bool getShowShadowDebug() const = 0;
        virtual void prepareFrameShadowDebug() = 0;

        virtual void setShowWireframe(bool show) = 0;
        virtual bool getShowWireframe() const = 0;

        virtual void setShowNavmeshDebug(bool show) = 0;
        virtual bool getShowNavmeshDebug() const = 0;
        virtual void updateNavmeshDebugMesh(const std::vector<glm::vec3>& vertices, const std::vector<uint32_t>& indices) = 0;
        virtual void clearNavmeshDebugMesh() = 0;

        // Plugin world-space mask editor override (VK-1359) — runtime flag, no pipeline recreate
        virtual void setWorldMaskDebugEnabled(bool enabled) = 0;
        virtual bool getWorldMaskDebugEnabled() const = 0;

        virtual void prepareFrameUICanvasOutlines() = 0;
        virtual void prepareFrameUIImages() = 0;

        virtual void setFrustumCullingEnabled(bool enabled) = 0;
        virtual void setOcclusionCullingEnabled(bool enabled) = 0;
        virtual void setLODSelectionEnabled(bool enabled) = 0;
        virtual void setLODCrossfadeEnabled(bool enabled) = 0;
        virtual void setMeshletFrustumCullingEnabled(bool enabled) = 0;
        virtual void setMeshletBackfaceCullingEnabled(bool enabled) = 0;
        virtual void setMeshletOcclusionCullingEnabled(bool enabled) = 0;

        virtual void setWBOITEnabled(bool enabled) = 0;

        virtual void setDistanceCullingEnabled(bool enabled) = 0;
        virtual void setCategoryDistance(uint32_t category, float distance) = 0;
        virtual void setShadowDistanceMultiplier(float multiplier) = 0;
        virtual void setGlobalLodBias(float bias) = 0;
        virtual void setFoliageDensityScale(float scale) = 0; // VK-1582

        virtual void setTerrainFrustumCullingEnabled(bool enabled) = 0;
        virtual void setTerrainMeshletCullingEnabled(bool enabled) = 0;

        virtual void setTerrainRenderingEnabled(bool enabled) = 0;
        virtual void setTerrainLODBias(float bias) = 0;
        virtual void setTerrainErrorThreshold(float threshold) = 0;
        virtual void setTerrainTextureScale(float scale) = 0;

        virtual void setUIViewportOffset(const glm::vec2& offset, const glm::vec2& panelSize) = 0;

        virtual void applyAtmosphereSettings(const render::atmosphere::AtmosphereSettings& settings) = 0;
        virtual render::atmosphere::AtmosphereSettings getAtmosphereSettings() const = 0;

        virtual void applyCloudSettings(const render::cloud::CloudSettings& settings) = 0;
        virtual render::cloud::CloudSettings getCloudSettings() const = 0;

        virtual void setSnowAccumulation(float value) = 0;
        virtual void setWetness(float value) = 0;

        virtual TerrainDrawHealth getTerrainDrawHealth() const { return {}; } // VK-1816
    };

}

