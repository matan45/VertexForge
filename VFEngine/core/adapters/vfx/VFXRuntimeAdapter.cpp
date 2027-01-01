#include "VFXRuntimeAdapter.hpp"
#include "VFXSceneRenderer.hpp"
#include "../../graphics/core/VulkanContext.hpp"
#include "../../graphics/render/vfx/compute/GPUVFXTypes.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/CoreComponents.hpp"
#include "components/PhysicsComponents.hpp"
#include "physics/BonePoseMath.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/project/SceneEvents.hpp"
#include "../../services/events/project/ResourceEvents.hpp"
#include "../../services/events/terrain/TerrainEvents.hpp"
#include "../../services/events/terrain/BrushEvents.hpp"
#include "../../services/events/lifecycle/AssetLifecycleEvents.hpp"
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include "print/Log.hpp"
#include "asset/AssetDatabase.hpp"  // VK-1460: canonicalize AssetSaved paths for config-cache invalidation

namespace core
{
    VFXRuntimeAdapter::VFXRuntimeAdapter()
    {
        subscribeTerrainNotifications();
    }

    VFXRuntimeAdapter::~VFXRuntimeAdapter() noexcept
    {
        unsubscribeTerrainNotifications();
        if (renderer)
        {
            renderer->cleanUp();
            renderer.reset();
        }
    }

    void VFXRuntimeAdapter::init(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (!renderer)
        {
            auto& device = *VulkanContext::getDevice();
            auto& swapChain = *VulkanContext::getSwapChain();
            renderer = std::make_unique<controllers::VFXSceneRenderer>(device, swapChain);
        }
        if (hasPendingLightingLayouts)
        {
            renderer->setLightingLayouts(pendingLightBufferLayout, pendingClusterGridLayout, pendingClusterLightGridLayout);
        }
        renderer->init(colorFormat, depthFormat);
    }

    void VFXRuntimeAdapter::cleanUp()
    {
        if (renderer)
        {
            renderer->cleanUp();
        }
    }

    void VFXRuntimeAdapter::recreate(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (renderer)
        {
            renderer->recreate(colorFormat, depthFormat);
        }
    }

    bool VFXRuntimeAdapter::isInitialized() const
    {
        return renderer && renderer->isInitialized();
    }

    services::VFXInstanceId VFXRuntimeAdapter::createInstance(const services::VFXRuntimeParams& params)
    {
        if (!renderer)
        {
            vfLogWarning("VFXRuntimeAdapter::createInstance called before init");
            return 0;
        }

        applyPendingConfigInvalidations(); // VK-1657

        controllers::VFXRuntimeParams controllerParams;
        controllerParams.vfxAssetPath = params.vfxAssetPath;
        controllerParams.worldTransform = params.worldTransform;
        controllerParams.loop = params.loop;
        controllerParams.entityId = params.entityId;
        controllerParams.priority = params.priority;
        controllerParams.cameraRelative = params.cameraRelative;
        controllerParams.autoDestroy = params.autoDestroy;
        controllerParams.seed = params.seed;
        controllerParams.poolable = params.poolable;
        controllerParams.persistent = params.persistent;

        return renderer->createInstance(controllerParams);
    }

    services::VFXInstanceId VFXRuntimeAdapter::createChannel(const std::string& path,
                                                             uint32_t particlesPerRequest)
    {
        if (!renderer)
        {
            vfLogWarning("VFXRuntimeAdapter::createChannel called before init");
            return 0;
        }

        applyPendingConfigInvalidations(); // VK-1657

        return renderer->createChannel(path, particlesPerRequest);
    }

    void VFXRuntimeAdapter::emitToChannel(services::VFXInstanceId id,
                                          const services::VFXChannelEmitParams& params)
    {
        if (renderer)
        {
            renderer->emitToChannel(id, params.position, params.scale, params.direction,
                                    params.packedTint, params.hasTint);
        }
    }

    void VFXRuntimeAdapter::destroyInstance(services::VFXInstanceId id)
    {
        if (renderer)
        {
            renderer->destroyInstance(id);
        }
    }

    std::vector<services::VFXInstanceId> VFXRuntimeAdapter::destroyTransientInstances()
    {
        if (!renderer)
            return {};

        return renderer->destroyTransientInstances();
    }

    void VFXRuntimeAdapter::applyInstanceOverrides(services::VFXInstanceId id, const services::VFXEmitterOverrides& overrides)
    {
        // Both structs must have the same field count; update both when adding new fields
        static_assert(sizeof(services::VFXEmitterOverrides) == sizeof(controllers::VFXEmitterOverrides),
            "VFXEmitterOverrides service/controller size mismatch - a field was added to one but not the other");

        if (renderer)
        {
            controllers::VFXEmitterOverrides ctrlOverrides;
            ctrlOverrides.spawnRate = overrides.spawnRate;
            ctrlOverrides.lifetime = overrides.lifetime;
            ctrlOverrides.startSize = overrides.startSize;
            ctrlOverrides.startSpeed = overrides.startSpeed;
            ctrlOverrides.stretchMultiplier = overrides.stretchMultiplier;
            ctrlOverrides.emitDirection = overrides.emitDirection;
            ctrlOverrides.startColor = overrides.startColor;
            ctrlOverrides.windDirection = overrides.windDirection;
            ctrlOverrides.windStrength = overrides.windStrength;
            ctrlOverrides.gravityStrength = overrides.gravityStrength;
            ctrlOverrides.gravityDirection = overrides.gravityDirection;
            ctrlOverrides.renderMode = overrides.renderMode;
            ctrlOverrides.softParticleDistance = overrides.softParticleDistance;
            ctrlOverrides.lightingInfluence = overrides.lightingInfluence;
            ctrlOverrides.collisionEnabled = overrides.collisionEnabled;
            ctrlOverrides.collisionLifetimeLoss = overrides.collisionLifetimeLoss;
            ctrlOverrides.shapeDimensions = overrides.shapeDimensions;
            ctrlOverrides.coneSpread = overrides.coneSpread;
            ctrlOverrides.blendMode = overrides.blendMode;
            ctrlOverrides.sortOrder = overrides.sortOrder;
            ctrlOverrides.colorTint = overrides.colorTint;
            renderer->applyInstanceOverrides(id, ctrlOverrides);
        }
    }

    void VFXRuntimeAdapter::setInstanceTransform(services::VFXInstanceId id, const glm::mat4& worldTransform)
    {
        if (renderer)
        {
            renderer->setInstanceTransform(id, worldTransform);
        }
    }

    void VFXRuntimeAdapter::playInstance(services::VFXInstanceId id)
    {
        if (renderer)
        {
            renderer->playInstance(id);
        }
    }

    void VFXRuntimeAdapter::stopInstance(services::VFXInstanceId id)
    {
        if (renderer)
        {
            renderer->stopInstance(id);
        }
    }

    void VFXRuntimeAdapter::resetInstance(services::VFXInstanceId id)
    {
        if (renderer)
        {
            renderer->resetInstance(id);
        }
    }

    bool VFXRuntimeAdapter::isInstancePlaying(services::VFXInstanceId id) const
    {
        return renderer ? renderer->isInstancePlaying(id) : false;
    }

    void VFXRuntimeAdapter::update(float deltaTime)
    {
        if (renderer)
        {
            applyPendingConfigInvalidations();

            updateSceneColliders();
            updateTerrainHeightfield();
            renderer->update(deltaTime);
        }
    }

    void VFXRuntimeAdapter::applyPendingConfigInvalidations()
    {
        // VK-1453: apply config-cache invalidations queued from AssetSaved on the
        // update thread (the notification is delivered on the publishing thread).
        // VK-1657: also drained before every create — the editor ticks VFX only while
        // instances exist, and entering Play creates them before the first tick.
        std::vector<std::string> invalidations;
        {
            std::lock_guard<std::mutex> lock(configInvalidationMutex);
            invalidations.swap(pendingConfigInvalidations);
        }
        for (const auto& path : invalidations)
        {
            // VK-1460: the config cache is keyed by the spawn path (vfxRef.resolve() =
            // canonical getPath(guid)), but AssetSaved carries the editor's raw save
            // path. Canonicalize to the same form (resolveAssetPath is idempotent) so
            // the erase actually matches — otherwise edited effects keep rendering the
            // stale config until the scene is reloaded.
            renderer->invalidateConfigCache(
                asset::AssetDatabase::instance().resolveAssetPath(path));
        }
    }

    void VFXRuntimeAdapter::setCamera(const services::VFXCameraParams& camera)
    {
        if (renderer)
        {
            renderer->setCamera(camera);
        }
    }

    void VFXRuntimeAdapter::setSceneDepthImageView(vk::ImageView depthView)
    {
        if (renderer)
        {
            renderer->setSceneDepthImageView(depthView);
        }
    }

    bool VFXRuntimeAdapter::needsPrevFrameDepth() const
    {
        return renderer && renderer->needsPrevFrameDepth();
    }

    void VFXRuntimeAdapter::setPrevFrameDepth(const std::vector<vk::ImageView>& slots, uint32_t readSlot, bool active)
    {
        if (renderer)
        {
            renderer->setPrevFrameDepth(slots, readSlot, active);
        }
    }

    void VFXRuntimeAdapter::recordComputeCommands(const vk::CommandBuffer& cmd)
    {
        if (renderer)
        {
            renderer->recordComputeCommands(cmd);
        }
    }

    void VFXRuntimeAdapter::recordDrawCommands(const vk::CommandBuffer& cmd)
    {
        if (renderer)
        {
            renderer->recordDrawCommands(cmd);
        }
    }

    bool VFXRuntimeAdapter::hasDistortionEmitters() const
    {
        return renderer && renderer->hasDistortionEmitters();
    }

    void VFXRuntimeAdapter::recordDistortionDrawCommands(const vk::CommandBuffer& cmd)
    {
        if (renderer)
        {
            renderer->recordDistortionDrawCommands(cmd);
        }
    }

    void VFXRuntimeAdapter::initDistortion(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (renderer)
            renderer->initDistortion(colorFormat, depthFormat);
    }

    void VFXRuntimeAdapter::recreateDistortion(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (renderer)
            renderer->recreateDistortion(colorFormat, depthFormat);
    }

    size_t VFXRuntimeAdapter::getInstanceCount() const
    {
        return renderer ? renderer->getInstanceCount() : 0;
    }

    void VFXRuntimeAdapter::setLightingLayouts(
        vk::DescriptorSetLayout lightBufferLayout,
        vk::DescriptorSetLayout clusterGridLayout,
        vk::DescriptorSetLayout clusterLightGridLayout)
    {
        // Cache in case renderer doesn't exist yet (called before init)
        pendingLightBufferLayout = lightBufferLayout;
        pendingClusterGridLayout = clusterGridLayout;
        pendingClusterLightGridLayout = clusterLightGridLayout;
        hasPendingLightingLayouts = lightBufferLayout && clusterGridLayout && clusterLightGridLayout;

        if (renderer) renderer->setLightingLayouts(lightBufferLayout, clusterGridLayout, clusterLightGridLayout);
    }

    void VFXRuntimeAdapter::updateLightingDescriptorSets(
        vk::DescriptorSet lightBufferSet,
        vk::DescriptorSet clusterGridSet,
        vk::DescriptorSet clusterLightGridSet)
    {
        if (renderer) renderer->updateLightingDescriptorSets(lightBufferSet, clusterGridSet, clusterLightGridSet);
    }

    void VFXRuntimeAdapter::setDistanceCullingEnabled(bool enabled)
    {
        if (renderer) renderer->setDistanceCullingEnabled(enabled);
    }

    void VFXRuntimeAdapter::setMaxDrawDistance(float distance)
    {
        if (renderer) renderer->setMaxDrawDistance(distance);
    }

    std::vector<services::IVFXRuntimeProvider::VFXProxyLight> VFXRuntimeAdapter::getActiveProxyLights() const
    {
        std::vector<VFXProxyLight> lights;
        if (!renderer)
            return lights;

        auto rendererLights = renderer->getActiveProxyLights();
        lights.reserve(rendererLights.size());
        for (const auto& src : rendererLights)
        {
            VFXProxyLight light;
            light.position = src.position;
            light.color = src.color;
            light.intensity = src.intensity;
            light.radius = src.radius;
            lights.push_back(light);
        }
        return lights;
    }

    services::IVFXRuntimeProvider::BudgetStats VFXRuntimeAdapter::getBudgetStats() const
    {
        BudgetStats stats{};
        if (renderer)
        {
            auto rs = renderer->getBudgetStats();
            stats.activeEmitters = rs.activeEmitters;
            stats.maxEmitters = rs.maxEmitters;
            stats.allocatedParticles = rs.allocatedParticles;
            stats.maxParticles = rs.maxParticles;
            std::copy(std::begin(rs.lodCounts), std::end(rs.lodCounts), std::begin(stats.lodCounts));
            stats.fragmentationPercent = rs.fragmentationPercent;
            stats.poolWarmSlots = rs.poolWarmSlots;
            stats.poolUsedSlots = rs.poolUsedSlots;
            stats.poolTotalSlots = rs.poolTotalSlots;
            stats.culledEmitters = rs.culledEmitters;
            stats.throttledEmitters = rs.throttledEmitters;
            stats.vfxCullDistance = rs.vfxCullDistance;
            stats.eventsThisFrame = rs.eventsThisFrame;
            stats.rawEventsThisFrame = rs.rawEventsThisFrame;
            stats.eventBudget = rs.eventBudget;
            stats.eventsDropped = rs.eventsDropped;
            stats.channelListeners = rs.channelListeners;
            stats.channelRawRequests = rs.channelRawRequests;
            stats.channelAcceptedRequests = rs.channelAcceptedRequests;
            stats.channelRingDroppedRequests = rs.channelRingDroppedRequests;
            stats.channelParticleDroppedRequests = rs.channelParticleDroppedRequests;
            stats.channelRequestBudget = rs.channelRequestBudget;
            stats.evictedInstances = rs.evictedInstances;
            stats.maxLiveInstances = rs.maxLiveInstances;
        }
        return stats;
    }

    services::IVFXRuntimeProvider::LODConfig VFXRuntimeAdapter::getLODConfig() const
    {
        LODConfig config{};
        if (renderer)
        {
            auto rc = renderer->getLODConfig();
            config.lod0Distance = rc.lod0Distance;
            config.lod1Distance = rc.lod1Distance;
            config.lod2Distance = rc.lod2Distance;
            config.transitionZone = rc.transitionZone;
        }
        return config;
    }

    void VFXRuntimeAdapter::setLODConfig(const LODConfig& config)
    {
        if (renderer)
        {
            controllers::VFXSceneRenderer::VFXLODConfig rc;
            rc.lod0Distance = config.lod0Distance;
            rc.lod1Distance = config.lod1Distance;
            rc.lod2Distance = config.lod2Distance;
            rc.transitionZone = config.transitionZone;
            renderer->setLODConfig(rc);
        }
    }

    std::optional<services::IVFXRuntimeProvider::PlaybackState> VFXRuntimeAdapter::capturePlaybackState(services::VFXInstanceId id) const
    {
        if (!renderer)
            return std::nullopt;
        auto state = renderer->capturePlaybackState(id);
        if (!state)
            return std::nullopt;
        PlaybackState result;
        result.emissionTime = state->emissionTime;
        result.spawnAccumulator = state->spawnAccumulator;
        result.wasPlaying = state->wasPlaying;
        result.wasActive = state->wasActive;
        return result;
    }

    void VFXRuntimeAdapter::seekInstance(services::VFXInstanceId id, float emissionTime, float spawnAccumulator)
    {
        if (renderer)
            renderer->seekInstance(id, emissionTime, spawnAccumulator);
    }

    services::IVFXRuntimeProvider::CullState VFXRuntimeAdapter::getCullState() const
    {
        CullState state;
        if (renderer)
        {
            auto rs = renderer->getCullState();
            state.valid = rs.valid;
            state.viewProj = rs.viewProj;
            state.cameraPos = rs.cameraPos;
            state.distanceCullEnabled = rs.distanceCullEnabled;
            state.maxDrawDistance = rs.maxDrawDistance;
        }
        return state;
    }

    void VFXRuntimeAdapter::setQualityTier(vfx::VFXQualityTier tier)
    {
        if (renderer)
            renderer->setQualityTier(tier);
    }

    void VFXRuntimeAdapter::setSignificanceBudget(uint32_t budget)
    {
        if (renderer)
            renderer->setSignificanceBudget(budget);
    }

    std::vector<services::IVFXRuntimeProvider::InstanceDebugInfo> VFXRuntimeAdapter::getInstanceDebugInfo() const
    {
        std::vector<InstanceDebugInfo> out;
        if (!renderer)
            return out;

        auto rendererInfos = renderer->getInstanceDebugInfo();
        out.reserve(rendererInfos.size());
        for (const auto& src : rendererInfos)
        {
            InstanceDebugInfo info;
            info.id = src.id;
            info.worldPosition = src.worldPosition;
            info.extents = src.extents;
            info.inFrustum = src.inFrustum;
            info.lod = src.lod;
            info.particleCount = src.particleCount;
            info.priority = src.priority;
            out.push_back(info);
        }
        return out;
    }

    std::vector<services::VFXInstanceRow> VFXRuntimeAdapter::getInstanceRows() const
    {
        return renderer ? renderer->getInstanceRows() : std::vector<services::VFXInstanceRow>{};
    }

    void VFXRuntimeAdapter::updateSceneColliders()
    {
        // Skip if no VFX instances are active
        if (renderer->getInstanceCount() == 0)
            return;

        // Refresh max colliders from physics settings periodically (~every 2 seconds at 60fps)
        if (++colliderSettingsRefreshCounter >= 120)
        {
            colliderSettingsRefreshCounter = 0;
            try
            {
                auto& dispatcher = events::EventDispatcher::instance();
                events::scene::GetPhysicsSettingsQuery query;
                auto physSettings = dispatcher.query(query);
                cachedMaxColliders = std::min(physSettings.maxVFXSceneColliders,
                                              render::vfx::GPUVFXConstants::MAX_SCENE_COLLIDERS);
            }
            catch (...) {}
        }

        uint32_t maxColliders = cachedMaxColliders;
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::ColliderComponent, components::WorldTransformComponent>();

        std::vector<render::vfx::GPUCollider> gpuColliders;
        gpuColliders.reserve(maxColliders);

        for (auto entity : view)
        {
            if (gpuColliders.size() >= maxColliders)
                break;
            if (!scene::isActiveInScene(registry, entity))
                continue;

            const auto& collider = view.get<components::ColliderComponent>(entity);
            if (collider.isTrigger)
                continue; // nothing collides with a trigger
            const glm::mat4& world = view.get<components::WorldTransformComponent>(entity).worldMatrix;

            // The offset turns and scales with the entity, and the shape takes its scale as a physics body does.
            render::vfx::GPUCollider gpu{};
            const glm::vec3 worldPos = glm::vec3(world * glm::vec4(collider.offset, 1.0f));
            const glm::vec3 scale(glm::length(glm::vec3(world[0])), glm::length(glm::vec3(world[1])),
                                  glm::length(glm::vec3(world[2])));

            const glm::quat quat = ::physics::rotationWithoutScale(world);
            gpu.rotation = glm::vec4(quat.x, quat.y, quat.z, quat.w);

            switch (collider.shape)
            {
                case components::ColliderShape::Box:
                    gpu.positionAndType = glm::vec4(worldPos, 1.0f);  // type 1 = Box
                    gpu.dimensions = glm::vec4(collider.size * 0.5f * scale, 0.0f);
                    break;

                case components::ColliderShape::Sphere:
                    gpu.positionAndType = glm::vec4(worldPos, 0.0f);  // type 0 = Sphere
                    gpu.dimensions = glm::vec4(collider.size.x * std::max({scale.x, scale.y, scale.z}), 0.0f, 0.0f, 0.0f);
                    break;

                case components::ColliderShape::Capsule:
                    gpu.positionAndType = glm::vec4(worldPos, 2.0f);  // type 2 = Capsule
                    gpu.dimensions = glm::vec4(collider.size.x * std::max(scale.x, scale.z),
                                               collider.height * 0.5f * scale.y, 0.0f, 0.0f);
                    break;

                default:
                    // Skip unsupported shapes (ConvexMesh, TriangleMesh, HeightField)
                    continue;
            }

            gpuColliders.push_back(gpu);
        }

        renderer->setSceneColliders(gpuColliders);
    }

    void VFXRuntimeAdapter::updateTerrainHeightfield()
    {
        if (terrainHeightfieldCached)
            return;

        try
        {
            auto& dispatcher = events::EventDispatcher::instance();
            events::terrain::GetTerrainHeightfieldQuery query;
            auto result = dispatcher.query(query);

            if (result.valid && !result.heights.empty())
            {
                render::vfx::GPUTerrainHeightfield header{};
                header.worldOriginX = result.worldOriginX;
                header.worldOriginZ = result.worldOriginZ;
                header.tileWorldSize = result.tileWorldSize;
                header.vertexSpacing = result.vertexSpacing;
                header.gridCountX = result.gridCountX;
                header.gridCountZ = result.gridCountZ;
                header.verticesPerTile = result.verticesPerTile;
                header.enabled = 1;

                renderer->setTerrainHeightfield(header, std::move(result.heights));
                terrainHeightfieldCached = true;
            }
            else
            {
                // No terrain yet — will retry next frame
                render::vfx::GPUTerrainHeightfield header{};
                header.enabled = 0;
                renderer->setTerrainHeightfield(header, {});
            }
        }
        catch (...)
        {
            // No terrain service registered — disable terrain collision
        }
    }

    void VFXRuntimeAdapter::subscribeTerrainNotifications()
    {
        if (!terrainSubscriptions.empty())
            return;

        auto& dispatcher = events::EventDispatcher::instance();

        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::terrain::TerrainCreatedNotification>(
                [this](const events::terrain::TerrainCreatedNotification&) {
                    terrainHeightfieldCached = false;
                }));

        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::terrain::TerrainDeletedNotification>(
                [this](const events::terrain::TerrainDeletedNotification&) {
                    terrainHeightfieldCached = false;
                }));

        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::terrain::TerrainLoadedNotification>(
                [this](const events::terrain::TerrainLoadedNotification&) {
                    terrainHeightfieldCached = false;
                }));

        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::brush::BrushAppliedNotification>(
                [this](const events::brush::BrushAppliedNotification&) {
                    terrainHeightfieldCached = false;
                }));

        // VK-1453: drop the cached parsed config when a .vfVFX asset is re-saved so the
        // next spawn picks up the edit. Queued here (delivered on the editor thread) and
        // applied on the update thread. Reuses this adapter's subscription/token list.
        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::resource::AssetSavedNotification>(
                [this](const events::resource::AssetSavedNotification& n) {
                    std::lock_guard<std::mutex> lock(configInvalidationMutex);
                    pendingConfigInvalidations.push_back(n.filePath);
                }));

        // VK-1898, VK-1900: published in the AssetLifecycle stage, with the render thread idle, so the mesh or
        // texture is replaced at once. The effect's config holds only the path, so it stays cached.
        terrainSubscriptions.push_back(
            dispatcher.subscribe<events::lifecycle::AssetReloadedNotification>(
                [this](const events::lifecycle::AssetReloadedNotification& n) {
                    if (!renderer) return;
                    if (n.type == resource::AssetType::Mesh)
                        renderer->reloadMesh(n.path);
                    else if (n.type == resource::AssetType::Texture)
                        renderer->reloadTexture(n.path);
                }));
    }

    void VFXRuntimeAdapter::unsubscribeTerrainNotifications()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        for (auto& token : terrainSubscriptions)
        {
            if (token.isValid())
                dispatcher.unsubscribe(token);
        }
        terrainSubscriptions.clear();
    }
}
