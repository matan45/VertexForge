#pragma once
#include "postprocess/PostProcessTypes.hpp"
#include "../core/OffScreen.hpp"
#include "occlusion/CameraOcclusionManager.hpp"
#include "material/MaterialManager.hpp"
#include "math/Frustum.hpp"
#include "terrain/TerrainHitResult.hpp"
#include "../../services/data/RenderHookTypes.hpp"
#include "../../services/data/RenderHookContext.hpp"
#include "../../services/data/CustomPipelineTypes.hpp"
#include "../../services/data/PostProcessEffectTypes.hpp"
#include "../../services/data/PluginTextureTypes.hpp"
#include "../../services/data/PipelineWarmupTypes.hpp"
#include "../../services/providers/render/IDecalRenderProvider.hpp"
#include "common/SharedCameraUBO.hpp"
#include "graph/RenderGraphTypes.hpp"
#include "raytracing/GPUTimestampQueryPool.hpp"
#include "stats/GpuTimingMath.hpp"
#include "gpudriven/billboard/BillboardGPUTypes.hpp"
#include <glm/glm.hpp>
#include <memory>
#include <string_view>
#include <vector>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace services
{
    class IVFXRuntimeProvider;
    class ITerrainRenderProvider;
    class IOceanRenderProvider;
    class IGrassRenderProvider;
    class IVegetationRenderProvider;
}

namespace core
{
    class Device;
    class SwapChain;
    class DeferredDeletionQueue;
    class TextureReloadSource;
    class ThreadCommandPoolManager;
}

namespace render::gpudriven
{
    class GPUDrivenRenderer;
    class TerrainRaycastPipeline;
}

namespace render::postprocess
{
    class PostProcessPipeline;
    struct CameraInfo;   // VK-1607: by-reference parameter of applyWaterSubmersion
}

namespace render::transparency
{
    class WBOITPipeline;
}

namespace render::decal
{
    class DecalPipeline;
}

namespace render::custom
{
    class CustomPipelineManager;
    class PluginTextureManager;
    struct CustomLightingSets;
}

namespace render::vfx
{
    class DistortionResources;
    class VFXDistortionComposite;
}

namespace render::upscaling
{
    class MotionVectorPass;
    class ReactiveMaskPass;
    class UpscaleManager;
}

namespace render::volumetric
{
    class VolumetricFogComposite;
    class VolumetricPipeline;
}

namespace render::gi
{
    class SSGIPipeline;
}

namespace render::ssr
{
    class SSRPipeline;
}


namespace render::graph
{
    class RenderGraph;
    class RenderGraphProfiler;
}

namespace render::atmosphere
{
    class AtmospherePipeline;
    class SkyEnvironmentCapture;
    struct AtmosphereSettings;
}

namespace render::cloud
{
    class CloudPipeline;
    struct CloudSettings;
}

namespace render
{
    class ClearColor;
    class IBL;
    class DebugRenderer;

    namespace ibl
    {
        class HdrEnvironmentCapture; // VK-1574: non-blocking HDR IBL bake
    }

    namespace probe
    {
        class ReflectionProbeManager; // VK-1577: local reflection probe bake
    }

    namespace mesh
    {
        class StaticMeshPipeline;
        struct MeshRenderData;
        struct CameraFrustumRenderData;
        struct AudioSphereRenderData;
        struct PhysicsColliderRenderData;
        struct LightGizmoRenderData;
        struct ClusterDebugRenderData;
        struct UICanvasOutlineRenderData;
        struct UICanvasImageRenderData;
    }

    namespace billboard
    {
        class BillboardPipeline;
        struct BillboardRenderData;
    }

    namespace text
    {
        class TextPipeline;
        struct TextRenderData;
    }

    namespace ui
    {
        class UIRenderPipeline;
        struct UIImageRenderData;
        class UITextPipeline;
        struct UITextRenderData;
    }

    namespace selection
    {
        class SelectionOutlineComposite; // VK-1490 editor selection outline
    }

    class RenderPassHandler
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;

        std::unique_ptr<ClearColor> clearColor;
        std::unique_ptr<IBL> iblRenderer;
        std::unique_ptr<mesh::StaticMeshPipeline> meshPipeline;
        std::unique_ptr<billboard::BillboardPipeline> billboardPipeline;
        std::unique_ptr<text::TextPipeline> textPipeline;
        std::unique_ptr<ui::UIRenderPipeline> uiPipeline;
        std::unique_ptr<ui::UITextPipeline> uiTextPipeline;
        std::unique_ptr<DebugRenderer> debugRenderer;
        std::unique_ptr<occlusion::CameraOcclusionManager> cameraOcclusionManager;
        std::unique_ptr<gpudriven::GPUDrivenRenderer> gpuDrivenRenderer;
        std::unique_ptr<gpudriven::TerrainRaycastPipeline> terrainRaycastPipeline;
        std::unique_ptr<postprocess::PostProcessPipeline> postProcessPipeline;
        std::unique_ptr<volumetric::VolumetricFogComposite> volumetricFogComposite;
        std::unique_ptr<gi::SSGIPipeline> ssgiPipeline;
        std::unique_ptr<ssr::SSRPipeline> ssrPipeline;
        std::unique_ptr<atmosphere::AtmospherePipeline> atmospherePipeline;
        std::unique_ptr<atmosphere::SkyEnvironmentCapture> skyEnvCapture; // VK-1569 dynamic sky->IBL ambient
        std::unique_ptr<ibl::HdrEnvironmentCapture> hdrEnvCapture; // VK-1574 non-blocking HDR IBL bake
        std::unique_ptr<probe::ReflectionProbeManager> reflectionProbes; // VK-1577 local probe bake
        // Tracks the last permutation the mesh/terrain pipelines were built with, so the 0<->N
        // transition recreates them exactly once instead of every frame.
        bool reflectionProbePermutationActive = false;
        // True while the mesh IBL descriptor is bound to the HDR capture's live maps (first-bind gate).
        bool hdrCaptureMeshBound = false;
        // Stored so the HDR capture can retire old source textures without a waitIdle.
        core::DeferredDeletionQueue* deletionQueue = nullptr;
        std::unique_ptr<cloud::CloudPipeline> cloudPipeline;
        std::unique_ptr<transparency::WBOITPipeline> wboitPipeline;
        bool wboitEnabled = true;

        std::unique_ptr<upscaling::MotionVectorPass> motionVectorPass;
        std::unique_ptr<upscaling::ReactiveMaskPass> reactiveMaskPass;
        // Set when the opaque-only scene color was copied this frame (consumed
        // by generateReactiveMask to generate the reactive mask)
        mutable bool preTransparencyCaptured = false;
        // Set by generateReactiveMask when it wrote this frame's reactive mask
        // (read by executeUpscaleGraphManaged to tag it for the upscaler)
        bool reactiveMaskReady = false;
        bool upscaleFirstFrame = true;

        std::unique_ptr<decal::DecalPipeline> decalPipeline;
        bool decalRenderingEnabled = true;

        // The switch of the billboard service; world markers only.
        bool billboardRenderingEnabled = true;

        std::unique_ptr<vfx::DistortionResources> distortionResources;
        std::unique_ptr<vfx::VFXDistortionComposite> distortionComposite;
        bool distortionInitialized = false;

        core::OffscreenResources& offscreenResources;

        std::unique_ptr<common::SharedCameraUBO> sharedCameraUBO;
        float currentSnowAccumulation = 0.0f;
        float currentWetness = 0.0f;
        // VK-1574: global IBL knobs pushed live into the set-0 CameraUBO each frame.
        glm::vec4 currentIblTintIntensity{1.0f};              // rgb = tint, a = intensity
        glm::vec4 currentIblRotation{1.0f, 0.0f, 0.0f, 0.0f}; // x = cos(theta), y = sin(theta)

        bool meshPipelineInitialized = false;
        std::vector<mesh::MeshRenderData> currentMeshDrawList;
        std::vector<mesh::MeshRenderData> customShaderMeshDrawList;
        std::vector<mesh::MeshRenderData> combinedMeshDrawList;
        const math::Frustum* currentFrustum = nullptr;

        bool billboardPipelineInitialized = false;
        std::vector<billboard::BillboardRenderData> currentBillboardDrawList;

        bool textPipelineInitialized = false;
        std::vector<text::TextRenderData> currentTextDrawList;

        bool uiPipelineInitialized = false;
        std::vector<ui::UIImageRenderData> currentUIImageDrawList;

        bool uiTextPipelineInitialized = false;
        std::vector<ui::UITextRenderData> currentUITextDrawList;

        bool debugRendererInitialized = false;
        glm::mat4 currentView{1.0f};
        glm::mat4 currentProjection{1.0f};        // JITTERED while the upscaler runs: what every pass rasterises with
        glm::mat4 unjitteredProjection{1.0f};
        glm::mat4 prevView{1.0f};
        glm::mat4 prevUnjitteredProjection{1.0f}; // VK-1662: motion vectors + Streamline constants only
        glm::vec2 currentJitterOffset{0.0f};
        uint32_t taaFrameIndex = 0;

        bool gpuDrivenRendererInitialized = false;
        bool asyncComputeActive = false;
        bool parallelSceneRecording = false;
        core::ThreadCommandPoolManager* sceneThreadPoolManager = nullptr;

        // VK-1490: editor selection (entt ids) for the silhouette outline passes
        std::vector<uint32_t> selectedEntityIds;

        // Scene recording stats
        mutable float lastSceneRecordingUs = 0.0f;
        mutable uint32_t lastSceneSecondaryCount = 0;
        glm::vec3 currentCameraPosition{0.0f};
        float currentNearPlane = 0.1f;
        float currentFarPlane = 1000.0f;
        float currentTime = 0.0f;
        double shaderTime = 0.0; // the same clock in double, for phases that are integrated (VK-1935)

        services::IVFXRuntimeProvider* vfxRuntimeProvider = nullptr;
        // VK-1502: frames elapsed since prevFrameDepth was (re)created; the sim binds the real depth (vs the
        // fallback) only once both flight slots have been populated by the DepthCopy pass.
        uint32_t prevFrameDepthReadyCounter = 0;
        // The copy this frame's DepthCopy writes. It alternates per rendered frame; the image index would repeat a
        // slot when the swapchain has an odd number of images.
        uint32_t prevFrameDepthWriteSlot = 0;
        services::ITerrainRenderProvider* terrainRenderProvider = nullptr;
        // VK-1582: global foliage density scale [0,1] (UE foliage.DensityScale parity). Stored here
        // because the foliage collector (FramePreparationSystem) reads it back via this handler.
        float foliageDensityScale = 1.0f;
        services::IOceanRenderProvider* oceanRenderProvider = nullptr;
        services::IGrassRenderProvider* grassRenderProvider = nullptr;

        mutable uint32_t lastOceanConfigVersion = 0;
        mutable bool oceanFFTInitialized = false;

        mutable std::unordered_map<std::string, bool> customShaderRequirementCache;
        material::CallbackId materialChangeCallbackId{};
        mutable bool lightOcclusionInitialized = false;
        bool vfxLightingInitialized = false;

        float brushOverlayRadius_ = 0.0f;
        float brushOverlayFalloff_ = 0.0f;
        float brushOverlayShape_ = 0.0f;
        float brushOverlayStampRotation_ = 0.0f;

        struct RegisteredRenderHook {
            plugin::RenderHookHandle handle;
            plugin::RenderPassHookPoint hookPoint;
            plugin::RenderHookCallback callback;
        };
        std::vector<RegisteredRenderHook> renderHooks;
        uint64_t nextRenderHookId = 1;

        // Plugin-owned custom pipelines/meshes (handle-based, all Vulkan engine-side)
        std::unique_ptr<custom::CustomPipelineManager> customPipelineManager;

        // Plugin-owned 2D textures + world-space mask binding (handle-based)
        std::unique_ptr<custom::PluginTextureManager> pluginTextureManager;

        // Additional frustums for RTT cameras — merged with main when loading terrain tiles.
        // Mutable because they are consumed (cleared) inside the const updateGPUDrivenSceneData().
        mutable std::vector<std::pair<math::Frustum, glm::vec3>> additionalTerrainFrustums;

        // Render graph
        std::unique_ptr<graph::RenderGraph> frameGraph;
        std::unique_ptr<graph::RenderGraphProfiler> graphProfiler;
        // Lazy init on first enable request from the profiler UI (GpuPassStats);
        // unsupported = timestamp queries unavailable, never retry
        bool graphProfilerInitialized = false;
        bool graphProfilerUnsupported = false;

        // VK-1529 tier 1: one timestamp pair bracketing draw() — i.e. the whole
        // offscreen command buffer. Two queries a frame, always collected, so the
        // status bar gets a real GPU number without paying for the per-pass chain.
        // Graphics queue only: async compute is submitted separately and carries
        // no timestamps, so work that overlaps perfectly costs no wall-clock here
        // and is correctly excluded, while an async stall shows up as real time.
        raytracing::GPUTimestampQueryPool frameTimePool;
        bool frameTimePoolInitialized = false;
        bool frameTimeUnsupported = false;
        bool frameTimeActiveThisFrame = false;
        float emaFrameGpuMs = 0.0f;
        bool frameGpuEmaSeeded = false;
        // Whether a slot holds a completed span to publish. Guards the very first
        // frame through each slot, where the queries have never been written.
        std::array<bool, core::MAX_FRAMES_IN_FLIGHT> frameTimeSlotWritten{};

        // EMA for the aux VT rows, keyed by scope name like the graph passes.
        timing::NamedEma vtEma;
        uint64_t vtEmaFrame = 0;
        static constexpr uint64_t kVtEmaMaxAgeFrames = 600;

        // Frames since enabling where the readback had nothing ready. Surfaced so a
        // dropped sample stays distinguishable from a real one in the history plot;
        // counted only after the first sample lands, so warmup does not inflate it.
        uint32_t droppedGpuSamples = 0;
        bool gpuSampleSeen = false;

        // VK-1480: aux GPU timestamps for work recorded inside the GPU-driven mesh pass
        // that RenderGraphProfiler can't see: the raw VT commands (RVT bake / SVT update /
        // feedback copy) plus the terrain-cost rows (GPU cull + VSM raster, depth
        // prepass + HiZ, terrain main draw). Same query-pool discipline as graphProfiler:
        // per-frame-in-flight slots, a dense written range read back a frame later, gated
        // on the profiler being enabled (GpuPassStats). Scope names must be string
        // literals (stored as const char*). Lazily init'd in syncGraphProfiler, cleaned
        // up beside graphProfiler.
        static constexpr uint32_t kVTTimestampScopes = 8;
        // Mutable: resetFrame/writeTimestamp are non-const, but the VT scopes are
        // recorded from the const draw path (like the other mutable frame-scratch state).
        mutable raytracing::GPUTimestampQueryPool vtTimestampPool;
        bool vtTimestampPoolInitialized = false;
        // Set per frame by beginVTTimestamps (profiler enabled + pool valid); read by
        // the scope brackets. Mutable: the scopes are written from const draw methods.
        mutable bool vtTimestampsActiveThisFrame = false;
        // Next free query index this frame (2 per scope, packed densely so readback
        // never touches an unwritten query when a VT path is inactive that frame).
        mutable uint32_t vtQueryCursor = 0;
        // Per frame-in-flight slot: queries written (dense, 2×scopes) and the scope
        // names in write order, so readback reads exactly the range and labels rows.
        mutable std::array<uint32_t, core::MAX_FRAMES_IN_FLIGHT> vtSlotQueryCount{};
        mutable std::array<std::vector<const char*>, core::MAX_FRAMES_IN_FLIGHT> vtSlotScopeNames{};
        graph::ResourceHandle sceneColorHandle;
        graph::ResourceHandle depthHandle;
        // VK-1490: imported per frame only while a selection outline is active
        graph::ResourceHandle selectionMaskHandle;
        std::unique_ptr<selection::SelectionOutlineComposite> selectionOutlineComposite;
        // Scoped MSAA: multisampled scene targets. Pre-resolve passes (ClearColor,
        // sky, clouds, opaque meshes) write these; the opaque pass resolves into
        // sceneColorHandle/depthHandle. Equal to the single-sample handles when MSAA
        // is off, so all write() calls stay valid unconditionally.
        graph::ResourceHandle sceneColorMSAAHandle;
        graph::ResourceHandle depthMSAAHandle;

    public:
        explicit RenderPassHandler(core::Device& device, core::SwapChain& swapChain,
                                   core::OffscreenResources& offscreenResources);
        ~RenderPassHandler();

        void init();

        void recreate();

        IBL* getIBL() const { return iblRenderer.get(); }

        mesh::StaticMeshPipeline* getMeshPipeline() const { return meshPipeline.get(); }
        bool isMeshPipelineInitialized() const { return meshPipelineInitialized; }

        // VK-1532: async material-pipeline warm-up, forwarded to the scene mesh pipeline.
        // Kicked off by the Core PipelineWarmupAdapter after a scene finishes loading.
        void beginPipelineWarmup(std::vector<std::string> extraPaths = {});
        services::PipelineWarmupStats getPipelineWarmupStats() const;

        void initMeshPipeline(bool enableGPUDriven = true);
        void reinitMeshPipelineWithDefaults();
        void reinitMeshPipelineWithIBL();
        void reinitMeshPipelineWithDynamicAmbient();          // VK-1569: bind the dynamic-ambient live maps
        [[nodiscard]] uint64_t computeAmbientCaptureEpoch() const; // VK-1569: sky-state hash driving recapture
        void reinitMeshPipelineWithHdrCapture();              // VK-1574: bind the HDR capture's live maps

        // VK-1577 — reflection probes.
        // Called at the render-texture point (before the async compute work and the frame graph): renders at
        // most one probe cube face this frame. Lazily creates the probe manager the first time a scene actually
        // contains a probe, so probe-free projects pay nothing — not even the ~8 MiB of cubes.
        // Returns whether a face was submitted.
        bool tickReflectionProbes();
        [[nodiscard]] probe::ReflectionProbeManager* getReflectionProbeManager() const
        {
            return reflectionProbes.get();
        }
        // Publishes the probe cubes + SSBO into the mesh pipeline's set 0, and flips the
        // REFLECTION_PROBES_ENABLED permutation when the scene crosses 0 <-> N baked probes.
        void syncReflectionProbeResources();
        // Re-binds the probe cubes + SSBO into set 0 after a mesh-pipeline reinit. cleanUpForReinit()
        // drops the cached handles, so every reinitMeshPipeline* path MUST call this once the new
        // descriptor set exists or local reflections silently fall back to the global environment.
        void republishProbeResources();

        // VK-1574: non-blocking HDR IBL apply/remove (called by IBLController). applyHdrEnvironment
        // sets the source, blocking-bakes only on the first bind, and rides the per-frame capture on
        // subsequent applies; removeHdrEnvironment reverts the mesh + skybox.
        void applyHdrEnvironment(std::string_view path);
        void removeHdrEnvironment();
        // VK-1900: the file was rewritten in place; everything that shows it takes the new one. The render thread is
        // idle, and before reloadTexture the caller waits for the GPU. The HDR needs no wait: the old environment
        // stays until the new bake publishes.
        bool usesTexture(const std::string& path) const;
        void reloadTexture(core::TextureReloadSource& source);
        void reloadHdrEnvironment(const std::string& path);
        bool isHdrEnvironmentActive() const { return hdrCaptureMeshBound; }
        // VK-1569/VK-1574: the dynamic sky and the HDR capture are mutually exclusive owners of the
        // mesh IBL descriptor. Both apply and remove have to respect this, or one silently unbinds
        // the other's ambient with no path back (applyAtmosphereSettings only reacts to the toggle
        // edge, so it never restores it).
        [[nodiscard]] bool isDynamicAmbientOwningMeshIbl() const;

        void setMeshDrawList(std::vector<mesh::MeshRenderData>&& meshes);
        void setCurrentFrustum(const math::Frustum* frustum) { currentFrustum = frustum; }

        void initBillboardPipeline();
        billboard::BillboardPipeline* getBillboardPipeline() const { return billboardPipeline.get(); }
        bool isBillboardPipelineInitialized() const { return billboardPipelineInitialized; }
        void setBillboardDrawList(std::vector<billboard::BillboardRenderData>&& billboards);

        void initTextPipeline();
        text::TextPipeline* getTextPipeline() const { return textPipeline.get(); }
        bool isTextPipelineInitialized() const { return textPipelineInitialized; }
        void setTextDrawList(std::vector<text::TextRenderData>&& textEntities);
        void appendTextDrawList(std::vector<text::TextRenderData>&& textEntities);
        void setFontFallbackChain(std::span<const std::string> fontPaths);

        // VK-1638: drop the cached atlas for a reimported .vfFont. Thread-safe — a
        // finished import is announced on the main thread (VK-1892); the teardown
        // happens on the render thread. Both text pipelines share one font cache, so
        // one call covers world text and UI text alike.
        void invalidateFont(const std::string& fontPath);

        void registerExternalTexture(const std::string& key, uint32_t imageIndex,
                                     vk::ImageView imageView, vk::Sampler sampler);

        // Drops the entry in both UI and Billboard external-texture caches. Required when the
        // underlying vk::ImageView/vk::Sampler are about to be destroyed (RTT teardown or resize),
        // otherwise the cached descriptor sets reference freed handles.
        void unregisterExternalTexture(const std::string& key);

        void initUIRenderPipeline();
        ui::UIRenderPipeline* getUIRenderPipeline() const { return uiPipeline.get(); }
        bool isUIRenderPipelineInitialized() const { return uiPipelineInitialized; }
        void setUIImageDrawList(std::vector<ui::UIImageRenderData>&& images);

        void initUITextPipeline();
        ui::UITextPipeline* getUITextPipeline() const { return uiTextPipeline.get(); }
        bool isUITextPipelineInitialized() const { return uiTextPipelineInitialized; }
        void setUITextDrawList(std::vector<ui::UITextRenderData>&& labels);

        void initDebugRenderer();
        void setCameraFrustumDrawList(std::vector<mesh::CameraFrustumRenderData>&& frustums);
        void setAudioSphereDrawList(std::vector<mesh::AudioSphereRenderData>&& spheres);
        void setPhysicsColliderDrawList(std::vector<mesh::PhysicsColliderRenderData>&& colliders);
        void setLightGizmoDrawList(std::vector<mesh::LightGizmoRenderData>&& gizmos);
        void setShowPhysicsDebug(bool show);
        bool getShowPhysicsDebug() const;
        void setShowClusterDebug(bool show);
        bool getShowClusterDebug() const;
        void setClusterDebugData(mesh::ClusterDebugRenderData&& data);
        void setUICanvasOutlineDrawList(std::vector<mesh::UICanvasOutlineRenderData>&& outlines);
        void setUICanvasImageDrawList(std::vector<mesh::UICanvasImageRenderData>&& images);
        void setWireframeMode(bool enabled);

        // VK-1490: editor selection outline — selected entt ids pushed per frame
        // by the editor (empty clears). Forwarded to the GPU-driven renderer,
        // which resolves them to GPU object slots for the SelectionMask pass.
        void setSelectedEntityDrawList(std::vector<uint32_t>&& entityIds);
        bool hasSelectedEntities() const { return !selectedEntityIds.empty(); }

        void setShowNavmeshDebug(bool show);
        bool getShowNavmeshDebug() const;
        void updateNavmeshDebugMesh(const std::vector<glm::vec3>& vertices, const std::vector<uint32_t>& indices);
        void clearNavmeshDebugMesh();

        // Rotates the camera history once per frame (VK-1662): the previous view + unjittered projection feed the
        // motion vectors and the Streamline constants; jitteredProjection becomes currentProjection.
        void setDebugCameraMatrices(const glm::mat4& view, const glm::mat4& jitteredProjection,
                                    const glm::mat4& projectionWithoutJitter);
        const glm::mat4& getUnjitteredProjection() const { return unjitteredProjection; }
        void setTAAJitterData(const glm::vec2& jitter, uint32_t frameIndex) { currentJitterOffset = jitter; taaFrameIndex = frameIndex; }
        bool isDebugRendererInitialized() const { return debugRendererInitialized; }
        DebugRenderer* getDebugRenderer() const { return debugRenderer.get(); }

        occlusion::CameraOcclusionManager* getCameraOcclusionManager() const { return cameraOcclusionManager.get(); }

        gpudriven::GPUDrivenRenderer* getGPUDrivenRenderer() const { return gpuDrivenRenderer.get(); }
        services::ITerrainRenderProvider* getTerrainRenderProvider() const { return terrainRenderProvider; } // VK-1573: foliage collector reads tiles + palette
        float getFoliageDensityScale() const { return foliageDensityScale; } // VK-1582: read by the foliage collector
        bool isGPUDrivenRendererInitialized() const { return gpuDrivenRendererInitialized; }
        void setAsyncComputeActive(bool active) { asyncComputeActive = active; }
        void setParallelSceneRecording(bool enabled, core::ThreadCommandPoolManager* poolManager = nullptr)
        {
            parallelSceneRecording = enabled;
            sceneThreadPoolManager = poolManager;
        }
        float getLastSceneRecordingUs() const { return lastSceneRecordingUs; }
        uint32_t getLastSceneSecondaryCount() const { return lastSceneSecondaryCount; }

        // Record all async-eligible compute work into the given command buffer
        // (light culling, grass, GI, atmosphere, clouds, VFX, ocean FFT). Motion vectors are NOT async: they need
        // this frame's depth, so the Upscale pass builds them on the graphics queue (VK-1662).
        void recordAsyncCompute(vk::CommandBuffer asyncCmd) const;

        void setDeletionQueue(core::DeferredDeletionQueue* queue);
        void setGPUDrivenCameraData(const glm::vec3& cameraPos, float nearPlane, float farPlane, float time = 0.0f);
        float getCurrentTime() const { return currentTime; }
        void setShaderTime(double time);

        void updateSharedCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                                   const glm::vec3& cameraPos, float time);
        vk::Buffer getSharedCameraBuffer() const;

        void setSnowAccumulation(float value) { currentSnowAccumulation = value; }
        void setWetness(float value) { currentWetness = value; }

        // VK-1574: precompute the env Y-rotation cos/sin once per change (cheap, no re-bake).
        void setIBLParams(float intensity, float rotationDeg, const glm::vec3& tint)
        {
            currentIblTintIntensity = glm::vec4(tint, intensity);
            const float r = glm::radians(rotationDeg);
            currentIblRotation = glm::vec4(glm::cos(r), glm::sin(r), 0.0f, 0.0f);
        }

        void setVisibleLightsFromBVH(const std::vector<uint32_t>& visibleLights);
        void clearVisibleLights();
        void readBackLightOcclusionResults();
        void readBackTerrainRaycastResults();
        // VK-1813: right after the frame slot's fence was waited (OffScreenViewPort::render); publishes the culling
        // counters the main view copied in that slot.
        void onCullingStatsFenceWaited(uint32_t slot);

        void setRaycastCursorUV(const glm::vec2& uv);
        void clearRaycastCursor();
        terrain::TerrainHitResult getTerrainHitResult() const;

        void setBrushOverlayParams(float radius, float falloff, float shape, float stampRotation = 0.0f);
        void updateBrushOverlayFromHitResult();
        void setStampOverlay(vk::Buffer buffer, uint32_t width, uint32_t height, float rotation);
        void clearStampOverlay();

        void setVFXRuntimeProvider(services::IVFXRuntimeProvider* provider);

        void setVFXDistanceCullingEnabled(bool enabled);
        void setVFXDrawDistance(float distance);
        void setBillboardDistanceCullingEnabled(bool enabled);
        void setBillboardDrawDistance(float distance);
        void setTerrainDistanceCullingEnabled(bool enabled);
        void setTerrainDrawDistance(float distance);
        void setFoliageDensityScale(float scale); // VK-1582

        void setTerrainRenderProvider(services::ITerrainRenderProvider* provider);
        void clearTerrainData();
        void evictTerrainTile(int32_t coordX, int32_t coordZ);
        void setSelectedTerrainTile(int32_t coordX, int32_t coordZ);
        void clearSelectedTerrainTile();

        void addTerrainFrustum(const math::Frustum& frustum, const glm::vec3& cameraPos);
        void clearAdditionalTerrainFrustums();

        void setGrassRenderProvider(services::IGrassRenderProvider* provider);
        void setVegetationRenderProvider(services::IVegetationRenderProvider* provider);

        void setOceanRenderProvider(services::IOceanRenderProvider* provider);
        void clearWaterData();

        void setViewMode(uint32_t mode);
        uint32_t getViewMode() const;

        void setFrustumCullingEnabled(bool enabled);
        void setOcclusionCullingEnabled(bool enabled);
        void setLODSelectionEnabled(bool enabled);
        void setLODCrossfadeEnabled(bool enabled);
        void setMeshletFrustumCullingEnabled(bool enabled);
        void setMeshletBackfaceCullingEnabled(bool enabled);
        void setMeshletOcclusionCullingEnabled(bool enabled);
        void setGlobalLodBias(float bias);
        void setTerrainFrustumCullingEnabled(bool enabled);
        void setTerrainMeshletCullingEnabled(bool enabled);

        void setWBOITEnabled(bool enabled);

        void setTerrainRenderingEnabled(bool enabled);
        void setTerrainLODBias(float bias);
        void setTerrainErrorThreshold(float threshold);
        void setTerrainTextureScale(float scale);

        void setBillboardRenderingEnabled(bool enabled);
        // Feed GPU mesh-shader billboards (worldMarker billboards). texturePaths[i]
        // pairs with instances[i] and is resolved to a bindless index inside the
        // GPU-driven renderer. Safe to call per-frame.
        void updateBillboards(std::vector<render::gpudriven::BillboardInstanceGPU> instances,
                              const std::vector<std::string>& texturePaths);

        void setDecalRenderingEnabled(bool enabled);
        void setDecalDrawList(const std::vector<services::DecalRenderData>& decals);

        occlusion::CameraRenderData* createCamera(occlusion::CameraId id, bool enableOcclusion = true);
        void removeCamera(occlusion::CameraId id);
        void setActiveCamera(occlusion::CameraId id);
        occlusion::CameraId getActiveCameraId() const;

        void initHiZ(occlusion::CameraId cameraId, vk::Image depthImage, vk::ImageView depthView,
                     vk::Format depthFormat);

        postprocess::PostProcessPipeline* getPostProcessPipeline() const { return postProcessPipeline.get(); }
        const glm::mat4& getPrevView() const { return prevView; }
        void resetUpscaleFirstFrame() { upscaleFirstFrame = true; }

        plugin::RenderHookHandle registerRenderHook(plugin::RenderPassHookPoint hookPoint,
                                                     plugin::RenderHookCallback callback);
        void unregisterRenderHook(plugin::RenderHookHandle handle);

        // Plugin custom render pipelines — draws are enqueued per frame and recorded
        // inside the scene pass (depth-tested against scene geometry).
        plugin::CustomPipelineHandle createCustomPipeline(const plugin::CustomPipelineDesc& desc);
        plugin::CustomMeshHandle uploadCustomMesh(plugin::CustomMeshData&& data);
        void enqueueCustomDraw(plugin::CustomDrawItem&& item);
        // VK-1673: draw() clears the queue, but a frame that is never drawn (minimized window, hidden
        // viewport) does not reach it. Main thread, before the frame's tasks queue new draws.
        void dropUnrenderedCustomDraws();
        void destroyCustomPipeline(plugin::CustomPipelineHandle handle);
        void destroyCustomMesh(plugin::CustomMeshHandle handle);

        // Plugin custom post-process effects (VK-1409) — full-screen read-modify-write
        // effects slotted into the post-process chain (ordered by priority relative
        // to the built-in tonemap). Forwarded to PostProcessPipeline.
        plugin::PostProcessEffectHandle registerPostProcessEffect(const plugin::PostProcessEffectDesc& desc);
        void updatePostProcessEffectParams(plugin::PostProcessEffectHandle handle, std::vector<std::byte>&& params);
        void setPostProcessEffectEnabled(plugin::PostProcessEffectHandle handle, bool enabled);
        void unregisterPostProcessEffect(plugin::PostProcessEffectHandle handle);

        // Plugin 2D textures + world-space mask (terrain dim / entity discard)
        plugin::PluginTextureHandle createPluginTexture2D(uint32_t width, uint32_t height,
                                                          plugin::TextureFormat format);
        void updatePluginTexture2D(plugin::PluginTextureHandle handle, std::vector<std::byte>&& data);
        void destroyPluginTexture2D(plugin::PluginTextureHandle handle);
        // VK-1488 — expose a plugin texture as a generic UI image source. register returns
        // the deterministic key ("__plugintex_<id>__") to place on UIImageComponent.externalTextureKey;
        // the per-frame repoint in draw() keeps its bindless slot pointed at the texture.
        std::string registerPluginUITexture(plugin::PluginTextureHandle handle);
        void unregisterPluginUITexture(plugin::PluginTextureHandle handle);
        void bindWorldMask(plugin::PluginTextureHandle handle,
                           const glm::vec3& worldMin, const glm::vec3& worldMax,
                           const plugin::WorldMaskParams& params);
        void unbindWorldMask();
        void setWorldMaskParams(const plugin::WorldMaskParams& params);
        float sampleWorldMask(float worldX, float worldZ) const;
        void setWorldMaskDebugEnabled(bool enabled);
        bool getWorldMaskDebugEnabled() const;
        custom::PluginTextureManager* getPluginTextureManager() const { return pluginTextureManager.get(); }

        void initVolumetricFogComposite(volumetric::VolumetricPipeline* volPipeline);
        void resetVolumetricFogComposite();
        volumetric::VolumetricFogComposite* getVolumetricFogComposite() const { return volumetricFogComposite.get(); }

        void initSSGI();
        void resetSSGI();
        gi::SSGIPipeline* getSSGIPipeline() const { return ssgiPipeline.get(); }

        void initSSR();
        void resetSSR();
        void applySSRSettings(const ::postprocess::SSRSettings& settings);
        ssr::SSRPipeline* getSSRPipeline() const { return ssrPipeline.get(); }

        void initAtmosphere();
        void resetAtmosphere();
        void applyAtmosphereSettings(const atmosphere::AtmosphereSettings& settings);
        atmosphere::AtmospherePipeline* getAtmospherePipeline() const { return atmospherePipeline.get(); }

        void initCloud();
        void resetCloud();
        void applyCloudSettings(const cloud::CloudSettings& settings);
        cloud::CloudPipeline* getCloudPipeline() const { return cloudPipeline.get(); }

        void cleanUp();

        // Returns the command buffer that still records: another one when the scene-end callback switched it.
        vk::CommandBuffer draw(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);
        // VK-1905: see graph::RenderGraph::setSceneEndCallback.
        void setSceneEndCallback(std::function<vk::CommandBuffer(vk::CommandBuffer)> callback);

        // VK-1502: true when a VFX emitter has depth-buffer collision enabled, so the OffScreenViewPort
        // knows to create the last-frame depth copies (prevFrameDepth). VFX is their only consumer (VK-1662).
        bool vfxNeedsPrevFrameDepth() const;

        // VK-1502: feed the VFX sim the last-frame depth views + which slot to sample this frame. Called
        // once per frame (from OffScreenViewPort::render) before both the sync and async compute dispatch.
        void updateVFXPrevFrameDepth();

    private:
        void initGPUDrivenRenderer();
        void updateGPUDrivenHiZ() const;
        bool materialRequiresCustomShader(const std::string& materialPath) const;
        static bool computeMaterialRequiresCustomShader(const std::string& materialPath);

        std::unordered_set<std::string> collectCustomShaderMaterials(
            const std::vector<mesh::MeshRenderData>& meshes) const;
        void updateDebugBoundingBoxState();
        void rebuildCombinedMeshDrawList();

        void recreateOverlayPipelines();
        void cleanUpPipelines() const;

        void updateGPUDrivenSceneData() const;
        void executeOcclusionPasses(const vk::CommandBuffer& commandBuffer) const;
        void dispatchTerrainRaycast(const vk::CommandBuffer& commandBuffer) const;
        void executePostProcess(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        // VK-1655: builds the upscaler's reactive mask at the start of the PreUpscalePostProcess pass, before
        // the pre-upscale effects overwrite the scene colour it diffs. Sets reactiveMaskReady.
        void generateReactiveMask(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);
        void executePreUpscalePostProcess(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void executePostUpscalePostProcess(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void updateSunScreenPosition() const;

        // VK-1607: fill the submersion fields of the post-process camera info. Was three verbatim
        // copies of a global "camera Y vs the ocean plane" test; water bodies made that wrong in
        // both directions (standing beside a raised pool triggered it, standing in a lake at a
        // different level did not), so the check is now XZ-aware and lives in exactly one place.
        void applyWaterSubmersion(render::postprocess::CameraInfo& camInfo) const;

        // Graph-managed dispatch variants (call *GraphManaged sub-pipeline methods)
        void drawSceneMeshesGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void drawGPUDrivenMeshPassGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                                               DebugRenderer* debugRendererPtr, bool hasCustomShaderMeshes, bool hasVFX) const;
        void recordParallelScenePassGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                                                 vk::DescriptorSet iblDescriptorSet, DebugRenderer* debugRendererPtr,
                                                 bool hasCustomShaderMeshes, bool wboitActive) const;
        void recordInlineScenePassGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                                               vk::DescriptorSet iblDescriptorSet, DebugRenderer* debugRendererPtr,
                                               bool hasCustomShaderMeshes, bool wboitActive) const;
        // Per-frame lighting descriptor sets for lit plugin custom pipelines
        // (returns empty sets until the gpu-driven renderer is initialized).
        custom::CustomLightingSets buildCustomLightingSets(vk::DescriptorSet iblDescriptorSet) const;
        // Once-per-frame poll: forwards the active RT shadow mask layout to the
        // custom pipeline manager (rebuilds lit pipelines when it first arrives).
        void syncCustomPipelineRTShadow();
        // Once-per-frame poll of the profiler UI's enable request (GpuPassStats):
        // lazy-inits the GPU pass profiler, reads back last frame's timestamps
        // and publishes the snapshot for the editor.
        void syncGraphProfiler(uint32_t imageIndex);

        // VK-1529 tier 1: the whole-frame GPU span. beginFrameTiming publishes
        // this slot's previous occupant (fence-guaranteed complete) then opens a
        // fresh span; endFrameTiming closes it. Both write outside any render
        // pass — draw() brackets the entire command buffer. Always on, so the
        // status bar has a GPU number with the profiler window closed.
        void beginFrameTiming(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);
        void endFrameTiming(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);

        // VK-1480: aux VT timestamp scopes (see vtTimestampPool). beginVTTimestamps
        // resets the pool + this frame's bookkeeping (call once, outside a render pass,
        // before the first VT command); a vtScopeBegin/vtScopeEnd pair brackets one raw
        // VT command scope (begin returns a handle to pass to end, UINT32_MAX when
        // inactive); endVTTimestamps records the slot's dense written range. All no-ops
        // unless the profiler is enabled and the pool is valid.
        void beginVTTimestamps(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        uint32_t vtScopeBegin(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex, const char* name) const;
        // Split begin for scopes recorded on a job thread (parallel scene recording):
        // vtScopeAlloc reserves the query pair + name on the RECORDING thread (the
        // cursor/name bookkeeping is not thread-safe), then the job writes the start
        // timestamp into its own secondary via vtScopeBeginAt. A scope that was
        // alloc'd MUST be written (begin+end) or readback stays NOT_READY all frame.
        uint32_t vtScopeAlloc(uint32_t imageIndex, const char* name) const;
        void vtScopeBeginAt(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                            uint32_t startQueryIndex) const;
        void vtScopeEnd(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex, uint32_t startQueryIndex) const;
        void endVTTimestamps(uint32_t imageIndex) const;
        void drawOverlaysGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void drawUIOverlaysGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void executeUpscaleGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);

        void executeRenderHooks(plugin::RenderPassHookPoint hookPoint,
                                const vk::CommandBuffer& commandBuffer,
                                uint32_t imageIndex) const;

        void initDistortionPass();
        void executeDistortionPass(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);

        // Copies the opaque-only scene color (pre-VFX/WBOIT) into
        // offscreenResources.preTransparencyColor for reactive mask generation.
        // No-op unless upscaling is active and its resources exist.
        void capturePreTransparencyColor(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        // Render graph
        bool hasBillboardsToDraw() const;
        void importFrameResources(uint32_t imageIndex);
        void buildFrameGraph(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex);

    public:
        graph::RenderGraphProfiler* getGraphProfiler() const { return graphProfiler.get(); }
    };
}
