#pragma once

#include "../render/vfx/billboard/VFXBillboardTypes.hpp"
#include "../render/vfx/compute/GPUVFXTypes.hpp"
#include "../../services/data/VFXTypes.hpp"
#include "vfx/VFXScalability.hpp"
#include "vfx/VFXSignificance.hpp" // VK-1503: significance-cap scorer / top-N selection
#include "vfx/VFXHandlePool.hpp"
#include "vfx/VFXChildSpawn.hpp" // VK-1501: GPU event->child region allocator + slot packing
#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>
#include <string>

namespace core
{
    class Device;
    class SwapChain;
}

namespace render::vfx
{
    class VFXScenePipeline;
    class VFXParticleSystem;
    class GPUVFXBufferManager;
    class GPUVFXComputePipeline;
    class VFXSceneGPUPipeline;
    class VFXMeshGPUPipeline;
    class VFXRibbonGPUPipeline;
    class VFXEmitterPool;
    class VFXDistortionPipeline;
    class VFXBindlessTextures;
}

namespace render::mesh
{
    class MeshGPUCache;
}

namespace controllers
{
    using VFXInstanceId = uint32_t;

    struct VFXEmitterOverrides
    {
        std::optional<float> spawnRate;
        std::optional<float> lifetime;
        std::optional<float> startSize;
        std::optional<float> startSpeed;
        std::optional<float> stretchMultiplier;
        std::optional<glm::vec3> emitDirection;
        std::optional<glm::vec4> startColor;
        std::optional<glm::vec3> windDirection;
        std::optional<float> windStrength;
        std::optional<float> gravityStrength;
        std::optional<glm::vec3> gravityDirection;
        std::optional<int> renderMode;
        std::optional<float> softParticleDistance;
        std::optional<float> lightingInfluence;
        std::optional<bool> collisionEnabled;
        std::optional<float> collisionLifetimeLoss;
        std::optional<glm::vec3> shapeDimensions;
        std::optional<float> coneSpread;
        // VK-1657
        std::optional<int> blendMode;
        std::optional<int> sortOrder;
        std::optional<glm::vec4> colorTint;
    };

    struct VFXRuntimeParams
    {
        std::string vfxAssetPath;
        glm::mat4 worldTransform{1.0f};
        bool loop = true;
        uint32_t entityId = 0;
        services::VFXEmitterPriority priority = services::VFXEmitterPriority::Normal;
        bool cameraRelative = false;
        bool autoDestroy = false;
        uint32_t seed = 0; // VK-1451: 0 => random seed chosen once at creation
        bool poolable = false; // VK-1453: opt into dormant-instance reuse (fire-and-forget only)
        bool persistent = false; // VK-1657: kept by destroyTransientInstances (the Play->Edit purge)
        std::optional<glm::vec3> injectedEmitterVelocity;
        std::optional<glm::vec4> startColorMultiplier;
        std::optional<float> startSizeMultiplier;
    };

    struct VFXRuntimeInstance
    {
        VFXInstanceId id = 0;
        std::unique_ptr<render::vfx::VFXParticleSystem> particleSystem;
        glm::mat4 worldTransform{1.0f};
        glm::mat4 prevWorldTransform{1.0f};
        glm::vec3 emitterVelocity{0.0f};
        render::vfx::VFXEmitterConfig config;
        bool loop = true;
        bool active = true;
        uint32_t entityId = 0;

        bool gpuDriven = false;
        uint32_t gpuEmitterIndex = UINT32_MAX;
        uint32_t gpuParticleOffset = 0;
        uint32_t gpuParticleCount = 0;
        float spawnAccumulator = 0.0f;
        float emissionTime = 0.0f;
        bool firstFrame = true;
        services::VFXEmitterPriority priority = services::VFXEmitterPriority::Normal;
        bool cameraRelative = false;

        uint8_t currentLOD = 0;
        float lodSpawnMultiplier = 1.0f;
        float lodBias = 0.0f;
        bool burstClampWarned = false;
        bool autoDestroy = false;
        uint32_t seed = 0; // VK-1451: stable per-instance RNG seed (set once at creation)
        std::optional<glm::vec3> injectedEmitterVelocity;

        // VK-1453 (Phase 4) — pooling + scalability per-instance state.
        bool poolable = false;                // opt into dormant reuse (fire-and-forget only)
        bool dormant = false;                 // retired-but-retained for later revival
        std::string assetPath;                // source .vfVFX path (dormant-pool key)
        float cullDistanceSqOverride = -1.0f; // <0 => use the global VFX cull distance
        int updateInterval = 1;               // >1 => simulate only every Nth frame
        int updatePhase = 0;                  // frame offset so throttled emitters spread out
        float waitingTime = 0.0f;             // time and spawns of the ticks since the last simulated one
        uint32_t waitingSpawns = 0;
        // The last tick wrote this instance's config and state and wants them simulated. False until the first tick of
        // a new instance: its slot still holds the last owner's.
        bool simulatesThisTick = false;

        // VK-1503 (M4 slice-c) — significance-cap soft-stop flag. When true the cap has
        // suppressed this instance's emission this frame; existing particles still
        // simulate and fade. Sole writer is applySignificanceCap(); sole reader is the
        // spawn gate in updateGPU/updateCPU.
        bool significanceEvicted = false;

        // VK-1500: a channel listener owns one large GPU slice and consumes batched
        // world-space spawn requests instead of running the authored emission schedule.
        bool channelListener = false;
        uint32_t channelParticlesPerRequest = 0;
        uint32_t channelRequestBase = 0;
        uint32_t channelAcceptedRequests = 0;
        std::vector<render::vfx::GPUVFXSpawnRequest> pendingChannelRequests;

        // VK-1501: GPU event->child fast path.
        // Parent: the packed eventChildSlot (child regions + inherit bits) marshalled into the GPU
        // emitter config; 0xFFFFFFFF = no fast-path child on any event.
        uint32_t resolvedEventChildSlot = 0xFFFFFFFFu;
        // Listener: set when this channel listener is fed by GPU event appends (owns one child region).
        bool gpuFastPathChild = false;
        uint32_t gpuChildRegion = 0xFFFFFFFFu; // 0xFFFFFFFF = not a GPU event->child listener

        // VK-1657: the creator owns this instance's lifetime across editor mode changes, so the
        // Play->Edit purge (destroyTransientInstances) keeps it. Copied from VFXRuntimeParams and
        // inherited by event sub-emitters and by the GPU event->child listeners a parent feeds.
        bool persistent = false;
        // VK-1657: the render mode the pipelines' per-slot entries were set up for at creation. A
        // renderMode override changes config.renderMode only, so pushEmitterRenderingConfig keeps
        // targeting these pipelines instead of creating a mesh/ribbon entry the slot never had.
        render::vfx::VFXRenderMode pipelineRenderMode = render::vfx::VFXRenderMode::Billboard;
    };

    class VFXSceneRenderer
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;

        std::unique_ptr<render::vfx::VFXScenePipeline> cpuPipeline;
        std::vector<render::vfx::VFXInstanceData> collectedInstances;

        std::unique_ptr<render::vfx::GPUVFXBufferManager> gpuBufferManager;
        std::unique_ptr<render::vfx::GPUVFXComputePipeline> gpuComputePipeline;
        // VK-1481: shared bindless texture table for all four GPU pipelines. Declared before them so
        // it is constructed first / destroyed last; each pipeline holds a raw pointer into it.
        std::unique_ptr<render::vfx::VFXBindlessTextures> bindlessTextures;
        std::unique_ptr<render::vfx::VFXSceneGPUPipeline> gpuRenderPipeline;
        std::unique_ptr<render::vfx::VFXMeshGPUPipeline> gpuMeshPipeline;
        std::unique_ptr<render::vfx::VFXRibbonGPUPipeline> gpuRibbonPipeline;
        std::unique_ptr<render::vfx::VFXDistortionPipeline> gpuDistortionPipeline;
        std::unique_ptr<render::mesh::MeshGPUCache> gpuMeshCache;
        std::unique_ptr<render::vfx::VFXEmitterPool> emitterPool;

        std::unordered_map<VFXInstanceId, VFXRuntimeInstance> instances;
        std::unordered_map<uint32_t, VFXInstanceId> emitterIndexToInstanceId;

        // Stable listener ordering makes global-ring overflow deterministic. The
        // rotating start index prevents one busy channel from starving later ones.
        std::unordered_map<std::string, VFXInstanceId> channelsByPath;
        // VK-1501 (review #3): GPU event->child listeners are keyed in a SEPARATE registry from
        // script channels (VK-1500) so the two never dedup onto one listener. A single listener can
        // serve only one spawn source per frame (its GPU child region OR channelAcceptedRequests),
        // so a shared instance silently zeroed the other role's spawns.
        std::unordered_map<std::string, VFXInstanceId> gpuChildChannelsByPath;
        std::vector<VFXInstanceId> channelOrder;
        // VK-1501: assigns each fast-path child channel (by asset path) one region in the GPU
        // event->child ring; released when the owning channel listener is destroyed.
        vfx::child::VFXChildRegionAllocator childRegionAllocator;
        // review #14: child-ring regions referenced by a live fast-path parent this frame (and
        // last, for the binding-11 ping-pong — a parent writes child requests one frame before the
        // listener consumes them). A GPU event->child listener whose region is in neither set has no
        // live parent that can feed it, so it skips its full-region dispatch that frame.
        std::unordered_set<uint32_t> activeChildRegions;
        std::unordered_set<uint32_t> prevActiveChildRegions;
        size_t channelRoundRobinStart = 0;
        uint64_t channelEmitSequence = 0;
        uint32_t channelRawRequestsThisFrame = 0;
        uint32_t channelAcceptedRequestsThisFrame = 0;
        uint32_t channelRingDroppedThisFrame = 0;
        uint32_t channelParticleDroppedThisFrame = 0;

        // VK-1460: emitter slots whose draw command was left live last frame. Used by the
        // selective draw-command clear in recordComputeCommands so a temporally-throttled
        // emitter keeps its (persistent, per-emitter) command on frames it skips dispatch,
        // while slots that transitioned to hidden (culled/inactive) are zeroed.
        std::unordered_set<uint32_t> liveDrawSlots;
        // VK-1898: slots whose mesh was reloaded. Their old draw command still counts the old mesh's indices, so the
        // next recordComputeCommands clears it even when the emitter is throttled and does not write a new one.
        // Newly allocated slots too: theirs is the last owner's, or was never written.
        std::unordered_set<uint32_t> staleDrawSlots;
        // Slots that got an owner since the last recordComputeCommands, which clears their particles and ribbon heads.
        std::unordered_set<uint32_t> newSlots;

        // VK-1453 (Phase 4) — parsed-config cache (skip re-reading .vfVFX on repeat
        // spawns) + dormant fire-and-forget instance pool for cheap reuse.
        std::unordered_map<std::string, render::vfx::VFXEmitterConfig> configCache;
        vfx::VFXHandlePool instancePool;

        // Deferred destruction queue to avoid per-instance waitIdle()
        // Each entry is (emitterIndex, frameWhenDestroyed)
        std::vector<std::pair<uint32_t, uint32_t>> pendingEmitterFrees;

        VFXInstanceId nextInstanceId = 1;
        bool initialized = false;
        bool gpuDrivenEnabled = true;
        uint32_t frameNumber = 0;
        static constexpr uint32_t FRAMES_BEFORE_FREE = 3;

        std::vector<render::vfx::GPUVFXEvent> lastFrameEvents;
        uint32_t lastFrameEventCount = 0;
        uint32_t lastFrameRawEventCount = 0;

        static constexpr uint32_t MAX_SUB_EMITTERS_PER_PARENT = 32;

        struct SubEmitterInstance
        {
            VFXInstanceId parentId = 0;
            VFXInstanceId subId = 0;
            float lifetime = 0.0f;
            float maxLifetime = 5.0f;
            bool finished = false;
        };

        std::vector<SubEmitterInstance> activeSubEmitters;

        glm::mat4 currentView{1.0f};
        glm::mat4 currentProjection{1.0f};
        glm::vec3 currentCameraPos{0.0f};
        float currentTime = 0.0f;
        double noiseTime = 0.0; // summed tick deltas; one clock for all emitters, so neighbours share a noise field

        uint32_t activeDistortionCount = 0;

        bool distanceCullingEnabled = false;
        float maxVFXDistSq = 0.0f;

        // VK-1453 (Phase 4) — global quality tier applied to scalability profiles at
        // instance creation, plus per-frame cull/throttle counters for the debug UI.
        vfx::VFXQualityTier currentTier = vfx::VFXQualityTier::High;
        uint32_t culledEmittersThisFrame = 0;
        uint32_t throttledEmittersThisFrame = 0;

        // VK-1503 (M4 slice-c) — significance cap. Budget 0 => disabled (byte-identical
        // with pre-VK-1503 behavior). Scratch buffers are reused every frame (no alloc).
        uint32_t significanceBudget = 0;           // max live effect instances (0 = unlimited)
        uint32_t significanceEvictedThisFrame = 0; // soft-stopped this frame (debug stat)
        bool significanceCapWasActive = false;     // clears stray flags once when disabled
        std::vector<vfx::VFXSignificanceCandidate> significanceScratch;
        std::vector<char> significanceEvictScratch;

        glm::vec4 frustumPlanes[6]{};
        bool frustumPlanesValid = false;

        float LOD0_DIST = 50.0f;
        float LOD1_DIST = 100.0f;
        float LOD2_DIST = 200.0f;
        float LOD_TRANSITION_ZONE = 10.0f;

        std::vector<render::vfx::GPUCollider> sceneColliders;
        uint32_t sceneColliderCount = 0;

        render::vfx::GPUTerrainHeightfield terrainHeader{};
        std::vector<float> terrainHeights;
        bool terrainDirty = true;

        // Cached lighting layouts (set before init, applied when pipelines are created)
        vk::DescriptorSetLayout cachedLightBufferLayout;
        vk::DescriptorSetLayout cachedClusterGridLayout;
        vk::DescriptorSetLayout cachedClusterLightGridLayout;
        bool hasLightingLayouts = false;

    public:
        explicit VFXSceneRenderer(core::Device& device, core::SwapChain& swapChain);
        ~VFXSceneRenderer();

        void init(vk::Format colorFormat, vk::Format depthFormat);
        void recreate(vk::Format colorFormat, vk::Format depthFormat);
        void cleanUp();

        bool isInitialized() const { return initialized; }

        bool isGPUDrivenEnabled() const { return gpuDrivenEnabled; }
        void setGPUDrivenEnabled(bool enabled);

        VFXInstanceId createInstance(const VFXRuntimeParams& params);
        VFXInstanceId createChannel(const std::string& path, uint32_t particlesPerRequest = 0,
                                    bool forGpuChild = false);
        void emitToChannel(VFXInstanceId id,
                           const glm::vec3& position,
                           float scale,
                           const glm::vec3& direction,
                           uint32_t packedTint,
                           bool hasTint);
        void destroyInstance(VFXInstanceId id);
        void destroyAllInstances();
        // VK-1657: destroy every non-persistent instance plus the dormant pool (the Play->Edit purge)
        // and return the destroyed ids. Deferred-free path like destroyInstance — no device wait.
        std::vector<VFXInstanceId> destroyTransientInstances();

        void applyInstanceOverrides(VFXInstanceId id, const VFXEmitterOverrides& overrides);
        void setInstanceTransform(VFXInstanceId id, const glm::mat4& worldTransform);
        void playInstance(VFXInstanceId id);
        void stopInstance(VFXInstanceId id);
        void resetInstance(VFXInstanceId id);
        bool isInstancePlaying(VFXInstanceId id) const;
        bool isInstanceActive(VFXInstanceId id) const;

        struct PlaybackState
        {
            float emissionTime = 0.0f;
            float spawnAccumulator = 0.0f;
            bool wasPlaying = true;
            bool wasActive = true;
        };
        std::optional<PlaybackState> capturePlaybackState(VFXInstanceId id) const;
        void seekInstance(VFXInstanceId id, float emissionTime, float spawnAccumulator);

        void update(float deltaTime);
        void setCamera(const services::VFXCameraParams& camera);

        void setSceneDepthImageView(vk::ImageView depthView);

        // VK-1502: depth-buffer collision. needsPrevFrameDepth() is true when any instance has depth
        // collision enabled; setPrevFrameDepth feeds the last-frame depth views + active slot to the sim.
        bool needsPrevFrameDepth() const;
        void setPrevFrameDepth(const std::vector<vk::ImageView>& slots, uint32_t readSlot, bool active);

        void setSceneColliders(const std::vector<render::vfx::GPUCollider>& colliders);
        void setTerrainHeightfield(const render::vfx::GPUTerrainHeightfield& header,
                                    std::vector<float> heights);

        void recordComputeCommands(vk::CommandBuffer cmd);

        void recordDrawCommands(vk::CommandBuffer cmd);

        bool hasDistortionEmitters() const;
        void initDistortion(vk::Format colorFormat, vk::Format depthFormat);
        void recreateDistortion(vk::Format colorFormat, vk::Format depthFormat);
        void recordDistortionDrawCommands(vk::CommandBuffer cmd);

        size_t getInstanceCount() const { return instances.size(); }
        size_t getTotalParticleCount() const;

        void setLightingLayouts(vk::DescriptorSetLayout lightBufferLayout,
                                vk::DescriptorSetLayout clusterGridLayout,
                                vk::DescriptorSetLayout clusterLightGridLayout);
        void updateLightingDescriptorSets(vk::DescriptorSet lightBufferSet,
                                          vk::DescriptorSet clusterGridSet,
                                          vk::DescriptorSet clusterLightGridSet);

        void setDistanceCullingEnabled(bool enabled) { distanceCullingEnabled = enabled; }
        void setMaxDrawDistance(float distance) { maxVFXDistSq = distance * distance; }

        // VK-1453 (Phase 4) — global VFX quality tier. Selects the scalability level for
        // each instance at creation; existing instances are not retroactively re-scaled.
        void setQualityTier(vfx::VFXQualityTier tier) { currentTier = tier; }

        // VK-1503 (M4 slice-c) — scene-wide live-instance budget for the significance
        // cap. 0 disables the cap (default; existing scenes are byte-identical).
        void setSignificanceBudget(uint32_t budget) { significanceBudget = budget; }
        uint32_t getSignificanceBudget() const { return significanceBudget; }

        // Camera + cull-state snapshot so the combo service can pre-cull off-screen
        // fire-and-forget effects before spawning them.
        struct VFXCullState
        {
            bool valid = false;
            glm::mat4 viewProj{1.0f};
            glm::vec3 cameraPos{0.0f};
            bool distanceCullEnabled = false;
            float maxDrawDistance = 0.0f;
        };
        VFXCullState getCullState() const;

        // Drop a cached parsed config so the next spawn of `path` re-reads it from disk.
        void invalidateConfigCache(const std::string& path);

        // VK-1898: a reimport rewrote this mesh; every mesh emitter that draws it takes the new file.
        // Main thread, with the render thread idle.
        void reloadMesh(const std::string& assetPath);

        // VK-1900: a reimport rewrote this texture; every emitter that samples it takes the new file, on its slot.
        // Emitters that could not load it before get a slot now.
        // Main thread, with the render thread idle; waits for the device only when an emitter uses the texture.
        void reloadTexture(const std::string& assetPath);

        struct VFXProxyLight
        {
            glm::vec3 position{0.0f};
            glm::vec3 color{1.0f};
            float intensity = 1.0f;
            float radius = 10.0f;
        };
        std::vector<VFXProxyLight> getActiveProxyLights() const;

        struct VFXBudgetStats
        {
            uint32_t activeEmitters = 0;
            uint32_t maxEmitters = 0;
            uint32_t allocatedParticles = 0;
            uint32_t maxParticles = 0;
            uint32_t lodCounts[4] = {0, 0, 0, 0};
            float fragmentationPercent = 0.0f;
            uint32_t poolWarmSlots = 0;
            uint32_t poolUsedSlots = 0;
            uint32_t poolTotalSlots = 0;
            // VK-1453 (Phase 4)
            uint32_t culledEmitters = 0;    // emitters skipped by frustum/distance cull this frame
            uint32_t throttledEmitters = 0; // emitters whose sim was skipped by updateInterval
            float vfxCullDistance = 0.0f;   // active max VFX draw distance (0 => unlimited)
            uint32_t eventsThisFrame = 0;
            uint32_t rawEventsThisFrame = 0;
            uint32_t eventBudget = 0;
            bool eventsDropped = false;
            uint32_t channelListeners = 0;
            uint32_t channelRawRequests = 0;
            uint32_t channelAcceptedRequests = 0;
            uint32_t channelRingDroppedRequests = 0;
            uint32_t channelParticleDroppedRequests = 0;
            uint32_t channelRequestBudget = 0;
            // VK-1503 (M4 slice-c)
            uint32_t evictedInstances = 0; // instances soft-stopped by the significance cap this frame
            uint32_t maxLiveInstances = 0; // active significance budget (0 => unlimited)
        };

        VFXBudgetStats getBudgetStats() const;

        // VK-1453 (Phase 4) — per-instance snapshot for the VFX debug window.
        struct VFXInstanceDebugInfo
        {
            VFXInstanceId id = 0;
            glm::vec3 worldPosition{0.0f};
            glm::vec3 extents{0.0f};
            bool inFrustum = true;
            uint8_t lod = 0;
            uint32_t particleCount = 0;
            uint8_t priority = 2;
        };
        std::vector<VFXInstanceDebugInfo> getInstanceDebugInfo() const;

        // VK-1818: one row per live instance; dormant (pooled) ones are left out.
        std::vector<services::VFXInstanceRow> getInstanceRows() const;

        struct VFXLODConfig
        {
            float lod0Distance = 50.0f;
            float lod1Distance = 100.0f;
            float lod2Distance = 200.0f;
            float transitionZone = 10.0f;
        };

        VFXLODConfig getLODConfig() const;
        void setLODConfig(const VFXLODConfig& config);

    private:
        void collectAllParticleInstances();
        void updateCPU(float deltaTime);
        void recordCPUDrawCommands(vk::CommandBuffer cmd);

        bool initGPUMode(vk::Format colorFormat, vk::Format depthFormat);
        void cleanupGPUMode();

        // VK-1526: resolve an optional PBR material (.vfMat/.vfMatInstance) and push it to a mesh emitter,
        // or clear it (empty path => the single-.vfImage path). Shared by createInstance + the revive path.
        void applyMeshMaterial(uint32_t emitterIndex, const std::string& materialPath);
        // VK-1900: every GPU emitter asks again for the textures its effect names.
        void retryEmitterTextures();
        // VK-1657: push alpha clip / blend / glow / sort to a GPU-driven instance's pipeline slots
        // (billboard always; mesh / ribbon per pipelineRenderMode). Shared by createInstance and
        // applyInstanceOverrides (blendMode / sortOrder overrides). No-op for CPU-simulated instances.
        void pushEmitterRenderingConfig(const VFXRuntimeInstance& instance);
        void updateGPU(float deltaTime);
        void recordGPUDrawCommands(vk::CommandBuffer cmd);
        void processPendingEmitterFrees();
        void processEvents();
        void cleanupFinishedSubEmitters(float deltaTime);
        void extractFrustumPlanes(const glm::mat4& viewProj);
        bool isEmitterInFrustum(const VFXRuntimeInstance& instance) const;
        bool isEmitterDistanceCulled(const VFXRuntimeInstance& instance) const;
        void updateInstanceLOD(VFXRuntimeInstance& instance) const;
        VFXInstanceId findLowestPriorityInstance(services::VFXEmitterPriority belowPriority) const;

        // VK-1503 (M4 slice-c) — rank live instances by significance and soft-stop the
        // least-significant fire-and-forget one-shots over the scene-wide budget.
        void applySignificanceCap();

        // VK-1453 (Phase 4) helpers.
        render::vfx::VFXEmitterConfig loadConfigCached(const std::string& path);
        uint32_t pickInstanceSeed(uint32_t explicitSeed);
        void configureInstanceEmitter(VFXInstanceId id, VFXRuntimeInstance& instance,
                                      services::VFXEmitterPriority priority, int maxParticlesCap);
        void reviveDormantInstance(VFXRuntimeInstance& instance, const VFXRuntimeParams& params,
                                   const render::vfx::VFXEmitterConfig& baseConfig,
                                   const vfx::VFXScalabilityLevel& level);
        void clearNewSlot(uint32_t emitterIndex);
        void retireInstanceToDormant(VFXInstanceId id);

        // VK-1501: resolve a GPU-driven parent's OnDeath/OnCollision fast-path children into
        // persistent channel listeners + ring regions, and pack the result into
        // resolvedEventChildSlot. No-op for channel listeners and CPU-simulated instances.
        void resolveFastPathChildren(VFXInstanceId parentId);

        render::vfx::GPUEmitterConfig toGPUConfig(
            const render::vfx::VFXEmitterConfig& cpuConfig,
            float deltaTime,
            uint32_t maxParticles,
            uint32_t seed) const;

        render::vfx::GPUEmitterState toGPUState(
            const VFXRuntimeInstance& instance) const;
    };
}
