#pragma once
#include <glm/glm.hpp>
#include "../../services/providers/render/IOffScreenProvider.hpp"
#include "../../services/data/RenderHookTypes.hpp"
#include "../core/BlitSource.hpp"
#include "../render/occlusion/CameraOcclusionManager.hpp"
#include "terrain/TerrainHitResult.hpp"
#include "terrain/BrushTypes.hpp"
#include "terrain/TerrainHydraulicErosion.hpp"
#include "postprocess/PostProcessTypes.hpp"
#include "postprocess/WeatherPostProcessState.hpp"
#include "../render/gi/GITypes.hpp"
#include "atmosphere/AtmosphereSettings.hpp"
#include "cloud/CloudSettings.hpp"
#include "types/RenderSettings.hpp"
#include "../render/lighting/LightStreamManager.hpp"
#include "../render/tools/ImmediateDebugTypes.hpp"
#include "../../services/providers/render/IDecalRenderProvider.hpp"
#include <functional>
#include <memory>
#include <string_view>
#include <string>
#include <vector>
#include <utility>
#include <optional>
#include <span>
#include <entt/entt.hpp>

namespace events
{
    struct SubscriptionToken;
}

namespace core
{
    class Device;
    class SwapChain;
    class AsyncComputeManager;
    class ThreadCommandPoolManager;
}

namespace render
{
    class OffScreenViewPort;
    class RenderPassHandler;
}

namespace render::gpudriven
{
    class BrushComputePipeline;
    class HydraulicErosionPipeline;
}

// VK-1594: taken by const reference only, so the definition stays in the .cpp
namespace render::mesh
{
    struct InMemoryMeshData;
}

namespace services
{
    class IVFXRuntimeProvider;
    class ITerrainRenderProvider;
    class IOceanRenderProvider;
    class IGrassRenderProvider;
    class IVegetationRenderProvider;
    struct BillboardRenderStats;
}

// VK-1816: returned by value, so the definition stays in the .cpp
namespace events::render::lightstreaming
{
    struct ShadowStreamingStats;
}

namespace controllers::offscreen
{
    class IBLController;
    class MeshAssetManager;
    class CameraController;
    class SceneBVHManager;
    class LightBVHManager;
    class FramePreparationSystem;
    class CullingStatsCollector;
}

namespace controllers
{
    class OffScreenController
    {
    private:
        core::SwapChain& swapChain;
        core::Device& device;
        std::unique_ptr<render::OffScreenViewPort> offScreen;

        std::unique_ptr<offscreen::IBLController> iblController;
        std::unique_ptr<offscreen::MeshAssetManager> meshAssetManager;
        std::unique_ptr<offscreen::CameraController> cameraController;
        std::unique_ptr<offscreen::SceneBVHManager> bvhManager;
        std::unique_ptr<offscreen::LightBVHManager> lightBvhManager;
        std::unique_ptr<offscreen::FramePreparationSystem> framePreparation;
        std::unique_ptr<offscreen::CullingStatsCollector> statsCollector;

        std::unique_ptr<events::SubscriptionToken> materialSavedSubscription;
        std::unique_ptr<events::SubscriptionToken> editorModeChangedSubscription;
        std::unique_ptr<events::SubscriptionToken> sceneClearedSubscription;
        std::unique_ptr<events::SubscriptionToken> terrainDeletedSubscription;
        std::unique_ptr<events::SubscriptionToken> tileRemovedSubscription;
        std::unique_ptr<events::SubscriptionToken> waterDeletedSubscription;
        std::unique_ptr<events::SubscriptionToken> entitySelectedSubscription;

        bool showBillboardIcons = true;
        bool showDebugRendering = true;
        bool showGrid = true;
        bool showPhysicsDebug = false;
        bool showClusterDebug = false;
        bool showShadowDebug = false;
        bool showWireframe = false;
        bool playModeActive = false;
        bool prevLeftMouseDown = false;
        glm::vec2 uiViewportOffset{0.0f, 0.0f};
        glm::vec2 uiViewportPanelSize{0.0f, 0.0f};
        postprocess::PostProcessSettings currentPostProcessSettings;
        postprocess::VolumetricQuality activeVolumetricQuality = postprocess::VolumetricQuality::Medium;
        render::atmosphere::AtmosphereSettings currentAtmosphereSettings;
        render::cloud::CloudSettings currentCloudSettings;

        // Scene-load fires ApplyShadowSettingsCommand before the GPU-driven renderer / shadow
        // system finish initializing, which would silently drop shadow quality + culling (the
        // renderer comes up on defaults). Cache the latest settings and re-apply once per frame
        // until the shadow system is initialized, then stop.
        types::RenderSettings pendingRenderSettings;
        bool hasPendingRenderSettings = false;

        // Same race for GI and volumetric fog: both need the GPU-driven renderer initialized.
        // GI is held here and fog re-applies currentPostProcessSettings.volumetricFog, each
        // retried once per frame from render() until it lands.
        render::gi::GISettings pendingGISettings;
        bool hasPendingGISettings = false;
        bool hasPendingVolumetricFog = false;

        // VK-1804: the last applyWeatherPostProcess write reached the post-process pipeline. While
        // false (the render handler does not exist yet), the next weather write is delivered even
        // when it changes nothing.
        bool weatherPostProcessDelivered = false;

        // VK-1810: the "Frame Generation requested but Reflex is unavailable" warning was written in the
        // last full post-process apply. Every apply re-evaluates the condition, so it is logged only when
        // it starts to hold.
        bool frameGenReflexWarningLogged = false;

    public:
        explicit OffScreenController();
        ~OffScreenController();

        void init();
        void recreate();
        void cleanUp();

        void iblSet(std::string_view iblPath);
        void iblSetCameraMatrices(const glm::mat4& view, const glm::mat4& projection);
        void iblSetParams(float intensity, float rotationDeg, const glm::vec3& tint); // VK-1574
        void iblRemove();

        std::string meshLoad(std::string_view meshPath);
        void meshUnload(const std::string& meshId);
        void meshRelease(const std::string& meshPath);
        // VK-1867: the file was rewritten in place. Drops both GPU copies and loads the mesh again if it was loaded.
        void meshReload(const std::string& meshPath);
        void textureRelease(const std::string& texturePath);
        // VK-1900: the file was rewritten in place. Main thread, render thread idle.
        void textureReload(const std::string& texturePath);
        void hdrReload(const std::string& hdrPath);
        void materialRelease(const std::string& materialPath);
        void meshUpdateCamera(render::occlusion::CameraId cameraId, const glm::mat4& view,
                              const glm::mat4& projection, const glm::vec3& cameraPos, float time = 0.0f);
        bool isMeshLoaded(const std::string& meshPath) const;
        std::vector<std::string> getLoadedMeshes() const;
        std::optional<services::MeshBounds> getMeshBoundingBox(const std::string& meshPath) const;

        void prepareCameras();
        void prepareFrameMeshes();
        void prepareFrameBillboards();
        void prepareFrameText();
        void setFontFallbackChain(std::span<const std::string> fontPaths);
        void invalidateFont(const std::string& fontPath);
        void prepareSceneData();
        void prepareFrameCameraFrustums();
        void prepareFrameAudioSpheres();
        void prepareFrameLightGizmos();

        void setShowBillboardIcons(bool show) { showBillboardIcons = show; }
        bool getShowBillboardIcons() const { return showBillboardIcons; }
        bool loadBillboardAtlas(const std::string& atlasPath);
        void setBillboardRenderingEnabled(bool enabled);
        // Zeros while the renderer draws no billboards; renderingEnabled is the renderer's own flag.
        services::BillboardRenderStats getBillboardStats() const;

        void setDecalRenderingEnabled(bool enabled);
        void setDecalDrawList(const std::vector<services::DecalRenderData>& decals);

        void setOcclusionCullingEnabled(bool enabled);

        void removeCamera(render::occlusion::CameraId id);

        void* render();
        void* render(const std::function<void()>& preRenderCallback);

        // VK-1673: the image render() presents for a swapchain image, and its size (runtime blit)
        core::BlitSource getPresentImage(uint32_t imageIndex) const;

        // VK-1673: see RenderPassHandler::dropUnrenderedCustomDraws
        void dropUnrenderedCustomDraws();

        // VK-1651: CPU readback of the final viewport image (thread-safe; see OffScreenViewPort)
        uint64_t requestViewportReadback(uint32_t settleFrames);
        services::ViewportReadbackResult takeViewportReadback(uint64_t ticket);

        services::CullingDebugStats getCullingStats() const;
        services::TerrainDrawHealth getTerrainDrawHealth() const; // VK-1816

        void applyShadowSettings(const types::RenderSettings& settings);
        // Applies whatever it can right now; returns true only once the shadow system is
        // initialized (i.e. shadow quality/pages actually took effect). Drives the retry.
        bool applyRenderSettingsInternal(const types::RenderSettings& settings);
        // Re-applies cached settings each frame until they fully land. Called from render().
        void retryPendingRenderSettings();
        services::ShadowStats getShadowStats() const;
        types::RTShadowStats getRTShadowStats() const;
        services::GPUPipelineStatus getGPUPipelineStatus() const;

        void setPlayMode(bool playMode);
        void waitForIdle();

        void setShowDebugRendering(bool show) { showDebugRendering = show; }
        bool getShowDebugRendering() const { return showDebugRendering; }

        void setShowGrid(bool show);
        bool getShowGrid() const { return showGrid; }
        void prepareGrid();

        void setShowPhysicsDebug(bool show);
        bool getShowPhysicsDebug() const { return showPhysicsDebug; }
        void prepareFramePhysicsColliders();

        // VK-1490: editor selection (raw entt ids) for the silhouette outline
        // passes. Forced empty while play mode is active.
        void setSelectedEntities(std::vector<uint32_t> entityIds);

        void setViewMode(uint32_t mode);
        uint32_t getViewMode() const;

        void setFrustumCullingEnabled(bool enabled);
        void setLODSelectionEnabled(bool enabled);
        void setLODCrossfadeEnabled(bool enabled);
        void setMeshletFrustumCullingEnabled(bool enabled);
        void setMeshletBackfaceCullingEnabled(bool enabled);
        void setMeshletOcclusionCullingEnabled(bool enabled);
        void setDistanceCullingEnabled(bool enabled);
        void setCategoryDistance(uint32_t category, float distance);
        void setShadowDistanceMultiplier(float multiplier);
        void setGlobalLodBias(float bias);
        void setFoliageDensityScale(float scale); // VK-1582
        void setTerrainFrustumCullingEnabled(bool enabled);
        void setTerrainMeshletCullingEnabled(bool enabled);

        void setWBOITEnabled(bool enabled);

        void setTerrainRenderingEnabled(bool enabled);
        void setTerrainLODBias(float bias);
        void setTerrainErrorThreshold(float threshold);
        void setTerrainTextureScale(float scale);

        void setShowClusterDebug(bool show) { showClusterDebug = show; }
        bool getShowClusterDebug() const { return showClusterDebug; }
        void prepareFrameClusterDebug();

        void setShowShadowDebug(bool show) { showShadowDebug = show; }
        bool getShowShadowDebug() const { return showShadowDebug; }
        void prepareFrameShadowDebug();

        void setShowWireframe(bool show);
        bool getShowWireframe() const { return showWireframe; }

        void setShowNavmeshDebug(bool show);
        bool getShowNavmeshDebug() const;
        void updateNavmeshDebugMesh(const std::vector<glm::vec3>& vertices, const std::vector<uint32_t>& indices);
        void clearNavmeshDebugMesh();

        void setWorldMaskDebugEnabled(bool enabled);
        bool getWorldMaskDebugEnabled() const;

        void updateImmediateDebugDrawList(render::mesh::ImmediateDebugDrawList drawList);

        void prepareFrameUICanvasOutlines();
        void prepareFrameUIImages();

        void setUIViewportOffset(const glm::vec2& offset, const glm::vec2& panelSize)
        {
            uiViewportOffset = offset;
            uiViewportPanelSize = panelSize;
        }

        void applyPostProcessSettings(const postprocess::PostProcessSettings& settings);
        // VK-1804: the Weather service's per-frame write. Patches the weather-driven values (fog
        // density and colour, rain droplets) into the live settings and pushes them to the fog and
        // the post-process pipeline only; never the upscaler, frame generation or Reflex.
        void applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state);
        // Volumetric-fog part of applyPostProcessSettings; returns false until the GPU-driven
        // renderer is initialized.
        bool applyVolumetricFogInternal(const postprocess::VolumetricFogSettings& fog);
        // Re-applies currentPostProcessSettings.volumetricFog until it lands. Called from render().
        void retryPendingVolumetricFog();
        postprocess::PostProcessSettings getPostProcessSettings() const;
        void setPostProcessEnabled(bool enabled);
        bool isPostProcessEnabled() const;

        void setVFXRuntimeProvider(services::IVFXRuntimeProvider* provider);
        void setTerrainRenderProvider(services::ITerrainRenderProvider* provider);
        void setOceanRenderProvider(services::IOceanRenderProvider* provider);
        void setGrassRenderProvider(services::IGrassRenderProvider* provider);
        void setVegetationRenderProvider(services::IVegetationRenderProvider* provider);

        void setRaycastCursorUV(const glm::vec2& uv);
        void clearRaycastCursor();
        terrain::TerrainHitResult getTerrainHitResult() const;

        void setBrushOverlayParams(float radius, float falloff, float shape, float stampRotation = 0.0f);

        bool applyBrushGPU(
            std::vector<float>& heightData,
            const terrain::BrushGPUParams& params);

        bool applyHydraulicErosionGPU(
            std::vector<float>& field,
            const std::vector<uint32_t>& validMask,
            const terrain::HydraulicGPUParams& params);

        void setStampData(
            const std::vector<float>& heights,
            uint32_t width, uint32_t height);
        void clearStampData();

        void setStampOverlay(vk::Buffer buffer, uint32_t width, uint32_t height, float rotation);
        void clearStampOverlay();

        render::RenderPassHandler* getRenderPassHandler() const;

        plugin::RenderHookHandle registerRenderHook(plugin::RenderPassHookPoint hookPoint,
                                                     plugin::RenderHookCallback callback);
        void unregisterRenderHook(plugin::RenderHookHandle handle);

        void addTerrainFrustum(const glm::mat4& viewProjection, const glm::vec3& cameraPos);
        void clearAdditionalTerrainFrustums();

            // GI settings
        void applyGISettings(const render::gi::GISettings& settings);
        // Applies nothing and returns false until the GPU-driven renderer is initialized.
        bool applyGISettingsInternal(const render::gi::GISettings& settings);
        // Applies pending GI settings once the renderer is ready. Called from render().
        void retryPendingGISettings();
        render::gi::GISettings getGISettings() const;
        render::gi::GIDebugStats getGIDebugStats() const;

        // Atmosphere settings
        void applyAtmosphereSettings(const render::atmosphere::AtmosphereSettings& settings);
        render::atmosphere::AtmosphereSettings getAtmosphereSettings() const;

        // Cloud settings
        void applyCloudSettings(const render::cloud::CloudSettings& settings);
        render::cloud::CloudSettings getCloudSettings() const;

        // Weather surface effects
        void setSnowAccumulation(float value);
        void setWetness(float value);

        // Light streaming settings
        void setLightStreamingConfig(const render::lighting::LightStreamingConfig& config);
        render::lighting::LightStreamingConfig getLightStreamingConfig() const;
        render::lighting::LightStreamingStats getLightStreamingStats() const;
        events::render::lightstreaming::ShadowStreamingStats getShadowStreamingStats() const;
        bool isLightStreamingRunning() const;
        void registerSectorLights(uint64_t sectorId, const std::vector<uint32_t>& lightEntityIds);
        void unregisterSectorLights(uint64_t sectorId);

        // VK-1594: baked HLOD proxy geometry pushed into MergedMeshBuffer from memory
        bool registerHLODMesh(const render::mesh::InMemoryMeshData& meshData);
        void releaseHLODMesh(const std::string& meshKey);

    private:
        std::unique_ptr<render::gpudriven::BrushComputePipeline> brushComputePipeline;
        std::unique_ptr<render::gpudriven::HydraulicErosionPipeline> hydraulicErosionPipeline;
        std::unique_ptr<core::AsyncComputeManager> asyncComputeManager;
        // Scene recording pools (separate from ShadowSystem's pools for VSM tiles)
        std::unique_ptr<core::ThreadCommandPoolManager> sceneThreadPoolManager;
    };
}
