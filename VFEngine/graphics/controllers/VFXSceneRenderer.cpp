#include "VFXSceneRenderer.hpp"
#include "../core/Device.hpp"
#include "../core/SwapChain.hpp"
#include "../core/TextureReloadSource.hpp"
#include "../render/vfx/scene/VFXScenePipeline.hpp"
#include "../render/vfx/particle/VFXParticleSystem.hpp"
#include "../render/vfx/compute/GPUVFXBufferManager.hpp"
#include "../render/vfx/compute/GPUVFXComputePipeline.hpp"
#include "../render/vfx/scene/VFXSceneGPUPipeline.hpp"
#include "../render/vfx/mesh/VFXMeshGPUPipeline.hpp"
#include "../render/vfx/ribbon/VFXRibbonGPUPipeline.hpp"
#include "../render/vfx/distortion/VFXDistortionPipeline.hpp"
#include "../render/vfx/bindless/VFXBindlessTextures.hpp"
#include "../render/vfx/particle/VFXEmitterPool.hpp"
#include "../render/vfx/mesh/VFXMeshMaterialResolver.hpp"
#include "../render/material/MaterialPBRExtractor.hpp"
#include "../render/mesh/MeshGPUCache.hpp"
#include "vfx/VFXEmitterConfigLoader.hpp"
#include "vfx/VFXModifierConfigLoader.hpp"
#include "vfx/VFXRuntimeDiagnostics.hpp"
#include "vfx/VFXChannelMath.hpp"
#include "vfx/VFXSortOrder.hpp"
#include "vfx/VFXParameterRegistry.hpp" // VK-1657: blendMode / sortOrder override ranges
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <unordered_set>

namespace controllers
{
    VFXSceneRenderer::VFXSceneRenderer(core::Device& device, core::SwapChain& swapChain)
        : device{device}
        , swapChain{swapChain}
    {
    }

    VFXSceneRenderer::~VFXSceneRenderer()
    {
        cleanUp();
    }

    void VFXSceneRenderer::applyMeshMaterial(uint32_t emitterIndex, const std::string& materialPath)
    {
        if (!gpuMeshPipeline)
        {
            return;
        }
        if (materialPath.empty())
        {
            gpuMeshPipeline->setEmitterMaterial(emitterIndex, {}); // clear -> single-.vfImage path
            return;
        }

        // VK-1526: pull the material's PBR texture set + scalars and resolve to the VFX-representable subset.
        // A failed extraction (invalid path) yields hasMaterial == false -> setEmitterMaterial clears it.
        const auto pbr = render::mesh::MaterialPBRExtractor::extractPBRFromPath(materialPath);
        const auto resolved = render::vfx::resolveVFXMeshMaterial(&pbr);
        if (resolved.warnSeparateOrmMaps)
        {
            static std::unordered_set<std::string> warned;
            if (warned.insert(materialPath).second)
            {
                vfLogWarning("VFX mesh material '{}' uses separate metallic/roughness/AO maps; VFX packs ORM "
                             "only — using the ORM/scalar path.", materialPath);
            }
        }
        gpuMeshPipeline->setEmitterMaterial(emitterIndex, resolved);
    }

    void VFXSceneRenderer::pushEmitterRenderingConfig(const VFXRuntimeInstance& instance)
    {
        if (!instance.gpuDriven)
        {
            return;
        }

        const auto& config = instance.config;
        const uint32_t slot = instance.gpuEmitterIndex;
        const glm::vec3 glowColor = ::vfx::VFXModifierConfigLoader::getGlowColorFromChain(config.modifiers);

        if (gpuRenderPipeline)
        {
            gpuRenderPipeline->setEmitterRenderingConfig(slot, config.alphaClipThreshold, config.blendMode,
                                                          glowColor, config.sortOrder);
        }

        if (gpuMeshPipeline && instance.pipelineRenderMode == render::vfx::VFXRenderMode::MeshParticle)
        {
            gpuMeshPipeline->setEmitterRenderingConfig(slot, config.alphaClipThreshold, config.blendMode,
                                                        glowColor, config.sortOrder);
        }

        if (gpuRibbonPipeline && instance.pipelineRenderMode == render::vfx::VFXRenderMode::Ribbon)
        {
            gpuRibbonPipeline->setEmitterRenderingConfig(slot, config.alphaClipThreshold, config.blendMode,
                                                          glowColor, config.sortOrder);
        }
    }

    void VFXSceneRenderer::init(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (initialized)
        {
            return;
        }

        cpuPipeline = std::make_unique<render::vfx::VFXScenePipeline>(device, swapChain);
        cpuPipeline->init(colorFormat, depthFormat);

        if (gpuDrivenEnabled)
        {
            if (!initGPUMode(colorFormat, depthFormat))
            {
                vfLogWarning("GPU-driven VFX initialization failed, falling back to CPU mode");
                gpuDrivenEnabled = false;
            }
        }

        initialized = true;
        vfLogInfo("VFX Scene Renderer initialized (GPU mode: {})", gpuDrivenEnabled ? "enabled" : "disabled");
    }

    void VFXSceneRenderer::recreate(vk::Format colorFormat, vk::Format depthFormat)
    {
        if (!initialized)
        {
            return;
        }

        if (cpuPipeline)
        {
            cpuPipeline->recreate(colorFormat, depthFormat);
        }

        if (gpuRenderPipeline)
        {
            gpuRenderPipeline->recreate(colorFormat, depthFormat);
        }

        if (gpuMeshPipeline)
        {
            gpuMeshPipeline->recreate(colorFormat, depthFormat);
        }

        if (gpuRibbonPipeline)
        {
            gpuRibbonPipeline->recreate(colorFormat, depthFormat);
        }
    }

    void VFXSceneRenderer::cleanUp()
    {
        if (!initialized)
        {
            return;
        }

        device.getLogicalDevice().waitIdle();

        destroyAllInstances();

        cleanupGPUMode();

        if (cpuPipeline)
        {
            cpuPipeline->cleanUp();
            cpuPipeline.reset();
        }

        initialized = false;
    }

    void VFXSceneRenderer::setGPUDrivenEnabled(bool enabled)
    {
        if (enabled == gpuDrivenEnabled)
        {
            return;
        }

        if (enabled && !gpuBufferManager)
        {
            vfLogWarning("Cannot enable GPU mode - GPU resources not initialized");
            return;
        }

        gpuDrivenEnabled = enabled;
        vfLogInfo("VFX GPU mode: {}", enabled ? "enabled" : "disabled");
    }

    VFXInstanceId VFXSceneRenderer::createInstance(const VFXRuntimeParams& params)
    {
        // Load the base emitter config (cache-aware: only successful loads are cached).
        render::vfx::VFXEmitterConfig baseConfig;
        if (!params.vfxAssetPath.empty())
        {
            baseConfig = loadConfigCached(params.vfxAssetPath);
        }

        // VK-1453: resolve the per-tier scalability level. A disabled profile yields a
        // neutral level, so effects without a profile behave byte-identically.
        const vfx::VFXScalabilityLevel level = vfx::resolveScalability(baseConfig.scalability, currentTier);
        if (!level.rendererEnabled)
        {
            return 0; // this effect is not spawned/drawn at the active quality tier
        }

        VFXInstanceId id = 0;
        bool revived = false;

        // VK-1453: reuse a dormant fire-and-forget instance of the same asset when
        // pooling is requested, instead of allocating a fresh id/record.
        if (params.poolable && !params.vfxAssetPath.empty())
        {
            VFXInstanceId reviveId = instancePool.acquire(params.vfxAssetPath);
            if (reviveId != 0)
            {
                auto it = instances.find(reviveId);
                if (it != instances.end())
                {
                    id = reviveId;
                    reviveDormantInstance(it->second, params, baseConfig, level);
                    revived = true;
                }
                // else: stale pool entry (record already gone) — fall through to fresh create.
            }
        }

        if (!revived)
        {
            id = nextInstanceId++;

            VFXRuntimeInstance instance;
            instance.id = id;
            instance.worldTransform = params.worldTransform;
            instance.loop = params.loop;
            instance.entityId = params.entityId;
            instance.priority = params.priority;
            instance.cameraRelative = params.cameraRelative;
            instance.autoDestroy = params.autoDestroy;
            instance.poolable = params.poolable;
            instance.persistent = params.persistent;
            instance.assetPath = params.vfxAssetPath;
            instance.injectedEmitterVelocity = params.injectedEmitterVelocity;

            // VK-1451: a stable per-instance RNG seed, chosen ONCE here. An explicit seed
            // (combo determinism) makes the emission schedule reproducible; otherwise pick
            // a random seed once so playback still varies between fresh effects — but no
            // longer re-randomizes every frame as it did before.
            instance.seed = pickInstanceSeed(params.seed);

            // Apply the resolved scalability level to the per-instance config/state.
            instance.config = baseConfig;
            if (params.startColorMultiplier.has_value())
                instance.config.startColor *= params.startColorMultiplier.value();
            if (params.startSizeMultiplier.has_value())
                instance.config.startSize *= params.startSizeMultiplier.value();
            instance.config.spawnRate *= level.spawnRateScale;
            if (level.cullDistance > 0.0f)
            {
                instance.cullDistanceSqOverride = level.cullDistance * level.cullDistance;
            }
            if (level.updateInterval > 1)
            {
                instance.updateInterval = level.updateInterval;
                instance.updatePhase = static_cast<int>(id % static_cast<uint32_t>(level.updateInterval));
            }

            // Acquire a GPU emitter slot (or fall back to CPU simulation).
            configureInstanceEmitter(id, instance, params.priority, level.maxParticles);

            instances[id] = std::move(instance);
        }

        if (instances[id].gpuDriven)
        {
            emitterIndexToInstanceId[instances[id].gpuEmitterIndex] = id;
        }
        const auto& storedConfig = instances[id].config;
        // VK-1657: the per-slot pipeline entries below are set up for this render mode.
        instances[id].pipelineRenderMode = storedConfig.renderMode;
        if (!storedConfig.texturePath.empty() && cpuPipeline)
        {
            cpuPipeline->setTexture(storedConfig.texturePath);
        }

        glm::vec3 glowColor = ::vfx::VFXModifierConfigLoader::getGlowColorFromChain(storedConfig.modifiers);

        if (cpuPipeline)
        {
            render::vfx::VFXFlipbookConfig fbConfig;
            fbConfig.rows = storedConfig.flipbookRows;
            fbConfig.columns = storedConfig.flipbookColumns;
            fbConfig.alphaClipThreshold = storedConfig.alphaClipThreshold;
            fbConfig.blendMode = storedConfig.blendMode; // VK-1472
            fbConfig.renderMode = storedConfig.renderMode;
            fbConfig.stretchMultiplier = storedConfig.stretchMultiplier;
            fbConfig.glowColor = glowColor;
            fbConfig.emissiveIntensity = storedConfig.emissiveIntensity;
            fbConfig.frameBlend = storedConfig.flipbookFrameBlend;
            fbConfig.frameRate = storedConfig.flipbookFrameRate;
            cpuPipeline->setFlipbookConfig(fbConfig);
        }

        if (gpuRenderPipeline && instances[id].gpuDriven)
        {
            gpuRenderPipeline->setEmitterTexture(instances[id].gpuEmitterIndex, storedConfig.texturePath);
            gpuRenderPipeline->setEmitterRenderMode(instances[id].gpuEmitterIndex,
                                                      static_cast<uint32_t>(storedConfig.renderMode));
            gpuRenderPipeline->setEmitterDistortionEnabled(instances[id].gpuEmitterIndex,
                                                            storedConfig.distortionEnabled);
        }
        
        if (gpuMeshPipeline && instances[id].gpuDriven &&
            storedConfig.renderMode == render::vfx::VFXRenderMode::MeshParticle)
        {
            gpuMeshPipeline->setEmitterMesh(instances[id].gpuEmitterIndex, storedConfig.meshPath);
            gpuMeshPipeline->setEmitterTexture(instances[id].gpuEmitterIndex, storedConfig.texturePath);
            applyMeshMaterial(instances[id].gpuEmitterIndex, storedConfig.materialPath); // VK-1526
        }

        if (gpuRibbonPipeline && instances[id].gpuDriven &&
            storedConfig.renderMode == render::vfx::VFXRenderMode::Ribbon)
        {
            gpuRibbonPipeline->setEmitterTexture(instances[id].gpuEmitterIndex, storedConfig.texturePath);
        }

        // VK-1657: alpha clip / blend / glow / sort for the same slots (independent per-slot field
        // writes, so setting them after the texture/mesh/material is equivalent).
        pushEmitterRenderingConfig(instances[id]);

        if (storedConfig.distortionEnabled)
        {
            activeDistortionCount++;
            if (gpuDistortionPipeline && instances[id].gpuDriven)
            {
                gpuDistortionPipeline->setEmitterDistortionTexture(
                    instances[id].gpuEmitterIndex, storedConfig.distortionTexturePath);
                gpuDistortionPipeline->setEmitterDistortionConfig(
                    instances[id].gpuEmitterIndex, storedConfig.distortionStrength);
            }
        }

        // VK-1501: resolve OnDeath/OnCollision GPU fast-path children (GPU-driven parents only).
        if (instances[id].gpuDriven)
            resolveFastPathChildren(id);

        vfLogDebug("Created VFX instance {} from asset: {} (GPU: {})",
                   id, params.vfxAssetPath, instances[id].gpuDriven);
        return id;
    }

    void VFXSceneRenderer::resolveFastPathChildren(VFXInstanceId parentId)
    {
        // Snapshot the per-event authoring we need first: createChannel() below mutates the
        // instances map (and can rehash it), so we must not hold a VFXRuntimeInstance& across it.
        struct PendingChild
        {
            bool collision = false; // false = OnDeath, true = OnCollision
            std::string path;
            bool inheritColor = false;
            bool inheritSize = false;
            bool inheritVelocity = false;
        };
        std::vector<PendingChild> pending;
        bool parentPersistent = false; // VK-1657
        {
            auto it = instances.find(parentId);
            if (it == instances.end() || it->second.channelListener)
                return;

            parentPersistent = it->second.persistent;
            const auto& events = it->second.config.events;
            const vfx::VFXEventType eligible[2] = {vfx::VFXEventType::OnDeath, vfx::VFXEventType::OnCollision};
            for (vfx::VFXEventType type : eligible)
            {
                const auto& tc = events.types[static_cast<size_t>(type)];
                // GPU fast path is opt-in and only applies to deterministic children (probability 1);
                // probability<1 (or an ineligible/disabled event) stays on the CPU readback path.
                // Also excluded when the event opts into `notify` (review #2): a notify source needs
                // the CPU-side VFXParticleEventNotification (StepOutput receivers, script listeners),
                // which the fast path bypasses entirely. Falling back to the CPU readback path both
                // publishes the notification AND still spawns the child sub-emitter.
                if (tc.enabled && tc.gpuFastPath && !tc.vfxPath.empty() && tc.probability >= 1.0f &&
                    !tc.notify)
                {
                    pending.push_back(PendingChild{type == vfx::VFXEventType::OnCollision, tc.vfxPath,
                                                   tc.inheritColor, tc.inheritSize,
                                                   tc.inheritVelocityScale > 0.0f});
                }
            }
        }

        uint32_t deathHalf = vfx::child::noneHalf();
        uint32_t collisionHalf = vfx::child::noneHalf();

        for (const auto& child : pending)
        {
            // Reuse (or create) the persistent channel listener for this child asset -- the same
            // lifecycle VK-1500 uses; createChannel dedups by path. Returns 0 when the asset is not
            // channel-compatible or a GPU slice can't be allocated -> fall back to the CPU path.
            VFXInstanceId childId = createChannel(child.path, 0, /*forGpuChild=*/true);
            if (childId == 0)
                continue;

            auto childIt = instances.find(childId);
            if (childIt == instances.end())
                continue;
            VFXRuntimeInstance& listener = childIt->second;

            if (!listener.gpuFastPathChild)
            {
                // First fast-path use of this channel: assign it a ring region.
                if (auto region = childRegionAllocator.acquire(child.path))
                {
                    listener.gpuFastPathChild = true;
                    listener.gpuChildRegion = *region;
                }

                // Depth-1: a fast-path child that itself declares a fast-path event cannot spawn a
                // grandchild GPU-side (its own eventChildSlot is never resolved). Warn once.
                bool grandchild = false;
                for (uint32_t i = 0; i < vfx::VFX_EVENT_TYPE_COUNT; ++i)
                {
                    const auto& gtc = listener.config.events.types[i];
                    if (gtc.enabled && gtc.gpuFastPath && !gtc.vfxPath.empty())
                    {
                        grandchild = true;
                        break;
                    }
                }
                if (grandchild && vfx::VFXRuntimeDiagnostics::instance().report(
                                      child.path, "GPU event->child spawning is depth-1"))
                {
                    vfLogWarning("VFX '{}' is used as a GPU event->child; its own GPU fast-path events "
                                 "are ignored (depth-1 only)",
                                 child.path);
                }
            }

            if (!listener.gpuFastPathChild)
                continue; // region pool exhausted -> CPU fallback for this event

            // VK-1657: the listener (shared by path) becomes persistent once a persistent parent feeds
            // its region, so the Play->Edit purge never releases a region a surviving parent writes.
            if (parentPersistent)
                listener.persistent = true;

            const uint32_t packedHalf = vfx::child::packHalf(
                listener.gpuChildRegion, child.inheritColor, child.inheritSize, child.inheritVelocity);
            if (child.collision)
                collisionHalf = packedHalf;
            else
                deathHalf = packedHalf;
        }

        if (auto it = instances.find(parentId); it != instances.end())
            it->second.resolvedEventChildSlot = vfx::child::packSlot(deathHalf, collisionHalf);
    }

    VFXInstanceId VFXSceneRenderer::createChannel(const std::string& path,
                                                   uint32_t particlesPerRequest,
                                                   bool forGpuChild)
    {
        if (path.empty() || !gpuDrivenEnabled || !gpuBufferManager)
        {
            if (vfx::VFXRuntimeDiagnostics::instance().report(
                    "VFX channel", "channel creation requires an initialized GPU VFX renderer"))
            {
                vfLogWarning("VFX channel creation failed: GPU VFX is unavailable");
            }
            return 0;
        }

        // Script channels (VK-1500) and GPU event->child listeners (VK-1501) dedup in SEPARATE
        // registries so they never collide on one shared listener (review #3).
        auto& registry = forGpuChild ? gpuChildChannelsByPath : channelsByPath;
        if (auto existing = registry.find(path); existing != registry.end())
        {
            auto instanceIt = instances.find(existing->second);
            if (instanceIt != instances.end() && instanceIt->second.channelListener)
            {
                if (particlesPerRequest != 0 &&
                    particlesPerRequest != instanceIt->second.channelParticlesPerRequest &&
                    vfx::VFXRuntimeDiagnostics::instance().report(
                        path, "channel already exists; the original particles-per-request value wins"))
                {
                    vfLogWarning("VFX channel '{}' already exists with {} particles/request (requested {})",
                                 path, instanceIt->second.channelParticlesPerRequest, particlesPerRequest);
                }
                return existing->second;
            }
            registry.erase(existing);
        }

        auto configOpt = vfx::VFXEmitterConfigLoader::loadFromFile(path);
        if (!configOpt.has_value())
        {
            if (vfx::VFXRuntimeDiagnostics::instance().report(path, "failed to load channel asset"))
                vfLogWarning("Failed to create VFX channel: cannot load asset '{}'", path);
            return 0;
        }

        render::vfx::VFXEmitterConfig config = std::move(configOpt.value());
        configCache[path] = config;

        const auto compatibility = vfx::channel::validateCompatibility(
            config.spawnRate, config.bursts);
        const auto particleCount = vfx::channel::resolveParticlesPerRequest(
            config.bursts,
            render::vfx::GPUVFXConstants::CHANNEL_PARTICLES_PER_EMITTER,
            particlesPerRequest != 0 ? std::optional<uint32_t>(particlesPerRequest) : std::nullopt);
        if (compatibility != vfx::channel::CompatibilityError::None || !particleCount)
        {
            if (vfx::VFXRuntimeDiagnostics::instance().report(
                    path, "channel assets must be deterministic immediate one-shot bursts"))
            {
                vfLogWarning("VFX asset '{}' is not channel-compatible or requests too many particles", path);
            }
            return 0;
        }
        const uint32_t selectedCount = particleCount.particlesPerRequest;

        auto allocation = gpuBufferManager->allocateEmitter(
            render::vfx::GPUVFXConstants::CHANNEL_PARTICLES_PER_EMITTER);
        if (allocation.emitterIndex == UINT32_MAX)
        {
            if (vfx::VFXRuntimeDiagnostics::instance().report(
                    path, "unable to allocate the dedicated GPU channel particle slice"))
            {
                vfLogWarning("VFX channel '{}' could not allocate {} contiguous GPU particles",
                             path, render::vfx::GPUVFXConstants::CHANNEL_PARTICLES_PER_EMITTER);
            }
            return 0;
        }

        const VFXInstanceId id = nextInstanceId++;
        VFXRuntimeInstance instance;
        instance.id = id;
        instance.assetPath = path;
        instance.config = std::move(config);
        instance.config.spawnRate = 0.0f;
        instance.config.bursts.clear();
        instance.pipelineRenderMode = instance.config.renderMode; // VK-1657: per-slot entries set up below
        instance.worldTransform = glm::mat4(1.0f);
        instance.prevWorldTransform = glm::mat4(1.0f);
        instance.loop = true;
        instance.active = true;
        instance.priority = services::VFXEmitterPriority::Critical;
        instance.poolable = false;
        instance.autoDestroy = false;
        instance.gpuDriven = true;
        instance.gpuEmitterIndex = allocation.emitterIndex;
        instance.gpuParticleOffset = allocation.particleOffset;
        instance.gpuParticleCount = allocation.particleCount;
        instance.seed = pickInstanceSeed(0);
        instance.channelListener = true;
        instance.channelParticlesPerRequest = selectedCount;
        instance.updateInterval = 1;
        instance.currentLOD = 0;
        instance.lodSpawnMultiplier = 1.0f;

        instances.emplace(id, std::move(instance));
        emitterIndexToInstanceId[allocation.emitterIndex] = id;
        clearNewSlot(allocation.emitterIndex);
        registry[path] = id;
        channelOrder.push_back(id);

        const auto& storedConfig = instances.at(id).config;
        const glm::vec3 glowColor =
            ::vfx::VFXModifierConfigLoader::getGlowColorFromChain(storedConfig.modifiers);
        if (gpuRenderPipeline)
        {
            gpuRenderPipeline->setEmitterTexture(allocation.emitterIndex, storedConfig.texturePath);
            gpuRenderPipeline->setEmitterRenderingConfig(allocation.emitterIndex,
                storedConfig.alphaClipThreshold, storedConfig.blendMode, glowColor, storedConfig.sortOrder);
            gpuRenderPipeline->setEmitterRenderMode(allocation.emitterIndex,
                static_cast<uint32_t>(storedConfig.renderMode));
            gpuRenderPipeline->setEmitterDistortionEnabled(allocation.emitterIndex,
                storedConfig.distortionEnabled);
        }
        if (gpuMeshPipeline && storedConfig.renderMode == render::vfx::VFXRenderMode::MeshParticle)
        {
            gpuMeshPipeline->setEmitterMesh(allocation.emitterIndex, storedConfig.meshPath);
            gpuMeshPipeline->setEmitterTexture(allocation.emitterIndex, storedConfig.texturePath);
            applyMeshMaterial(allocation.emitterIndex, storedConfig.materialPath); // VK-1526
            gpuMeshPipeline->setEmitterRenderingConfig(allocation.emitterIndex,
                storedConfig.alphaClipThreshold, storedConfig.blendMode, glowColor, storedConfig.sortOrder);
        }
        if (gpuRibbonPipeline && storedConfig.renderMode == render::vfx::VFXRenderMode::Ribbon)
        {
            gpuRibbonPipeline->setEmitterTexture(allocation.emitterIndex, storedConfig.texturePath);
            gpuRibbonPipeline->setEmitterRenderingConfig(allocation.emitterIndex,
                storedConfig.alphaClipThreshold, storedConfig.blendMode, glowColor, storedConfig.sortOrder);
        }
        if (storedConfig.distortionEnabled)
        {
            ++activeDistortionCount;
            if (gpuDistortionPipeline)
            {
                gpuDistortionPipeline->setEmitterDistortionTexture(
                    allocation.emitterIndex, storedConfig.distortionTexturePath);
                gpuDistortionPipeline->setEmitterDistortionConfig(
                    allocation.emitterIndex, storedConfig.distortionStrength);
            }
        }

        vfLogInfo("Created GPU VFX channel {} for '{}' ({} particles/request, {} capacity)",
                  id, path, selectedCount, allocation.particleCount);
        return id;
    }

    void VFXSceneRenderer::emitToChannel(VFXInstanceId id,
                                         const glm::vec3& position,
                                         float scale,
                                         const glm::vec3& direction,
                                         uint32_t packedTint,
                                         bool hasTint)
    {
        auto it = instances.find(id);
        if (it == instances.end() || !it->second.channelListener)
        {
            if (vfx::VFXRuntimeDiagnostics::instance().report(
                    "VFX channel", "emit requested for an invalid channel id"))
                vfLogWarning("Ignoring VFX channel emit for invalid channel id {}", id);
            return;
        }

        const auto finiteVec3 = [](const glm::vec3& value) {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        };
        if (!finiteVec3(position))
            return;
        scale = vfx::channel::sanitizeScale(scale);

        render::vfx::GPUVFXSpawnRequest request{};
        request.position = position;
        request.scale = scale;
        request.direction = finiteVec3(direction)
            ? vfx::channel::sanitizeDirection(direction)
            : glm::vec3(0.0f);
        request.packedColor = packedTint;
        request.flags = hasTint ? render::vfx::SpawnRequestFlags::HasTint : 0u;

        request.seed = vfx::channel::deriveRequestSeed(++channelEmitSequence, position);

        it->second.pendingChannelRequests.push_back(request);
    }

    render::vfx::VFXEmitterConfig VFXSceneRenderer::loadConfigCached(const std::string& path)
    {
        auto cacheIt = configCache.find(path);
        if (cacheIt != configCache.end())
        {
            return cacheIt->second;
        }

        auto configOpt = vfx::VFXEmitterConfigLoader::loadFromFile(path);
        if (configOpt.has_value())
        {
            // Cache only successful loads so a missing file keeps retrying (and warning)
            // exactly as before, while repeat spawns of a valid asset skip the re-parse.
            auto inserted = configCache.emplace(path, std::move(configOpt.value()));
            return inserted.first->second;
        }

        vfLogWarning("Failed to load VFX asset: {}, using default config", path);
        return render::vfx::VFXEmitterConfig{};
    }

    void VFXSceneRenderer::invalidateConfigCache(const std::string& path)
    {
        configCache.erase(path);
    }

    void VFXSceneRenderer::reloadMesh(const std::string& assetPath)
    {
        if (!gpuMeshPipeline || !gpuMeshCache || !gpuBufferManager)
        {
            return;
        }

        // The cache keys on the path as the effect wrote it, so one asset may be cached under several ids.
        for (const std::string& meshId : gpuMeshCache->getLoadedMeshIds())
        {
            if (asset::isSameAsset(meshId, assetPath))
            {
                gpuMeshPipeline->detachMesh(meshId);
                gpuMeshCache->unloadMesh(meshId); // waits for the GPU
            }
        }

        for (const auto& [id, instance] : instances)
        {
            if (!instance.gpuDriven || instance.pipelineRenderMode != render::vfx::VFXRenderMode::MeshParticle ||
                !asset::isSameAsset(instance.config.meshPath, assetPath))
            {
                continue;
            }

            const uint32_t slot = instance.gpuEmitterIndex;
            gpuMeshPipeline->setEmitterMesh(slot, instance.config.meshPath);
            // updateGPU writes this count every tick, but a paused Play has no tick: clearDrawCommand puts it into the
            // draw command then. Same condition as updateGPU: another renderMode override draws the quad's count.
            if (instance.config.renderMode == render::vfx::VFXRenderMode::MeshParticle)
            {
                gpuBufferManager->updateEmitterDrawIndexCount(slot, gpuMeshPipeline->getEmitterMeshIndexCount(slot));
            }
            staleDrawSlots.insert(slot);
        }
    }

    void VFXSceneRenderer::reloadTexture(const std::string& assetPath)
    {
        const bool inTable = bindlessTextures && bindlessTextures->usesTexture(assetPath);
        const bool inCpuPipeline = cpuPipeline && cpuPipeline->usesTexture(assetPath);
        if (!inTable && !inCpuPipeline)
        {
            return;
        }

        device.getLogicalDevice().waitIdle();
        core::TextureReloadSource source(device, assetPath);
        if (inTable)
        {
            bindlessTextures->reloadTexture(source);
            if (bindlessTextures->forgetFailed(source))
            {
                retryEmitterTextures();
            }
        }
        if (inCpuPipeline)
        {
            cpuPipeline->reloadTexture(source);
        }
    }

    void VFXSceneRenderer::retryEmitterTextures()
    {
        // The pipelines ignore a path they already hold, so only the emitters with a default slot load anything.
        for (const auto& [id, instance] : instances)
        {
            if (!instance.gpuDriven)
            {
                continue;
            }

            const uint32_t slot = instance.gpuEmitterIndex;
            const auto& config = instance.config;
            if (gpuRenderPipeline)
            {
                gpuRenderPipeline->setEmitterTexture(slot, config.texturePath);
            }
            if (gpuMeshPipeline && instance.pipelineRenderMode == render::vfx::VFXRenderMode::MeshParticle)
            {
                gpuMeshPipeline->setEmitterTexture(slot, config.texturePath);
                applyMeshMaterial(slot, config.materialPath);
            }
            if (gpuRibbonPipeline && instance.pipelineRenderMode == render::vfx::VFXRenderMode::Ribbon)
            {
                gpuRibbonPipeline->setEmitterTexture(slot, config.texturePath);
            }
            if (gpuDistortionPipeline && config.distortionEnabled)
            {
                gpuDistortionPipeline->setEmitterDistortionTexture(slot, config.distortionTexturePath);
            }
        }
    }

    uint32_t VFXSceneRenderer::pickInstanceSeed(uint32_t explicitSeed)
    {
        if (explicitSeed != 0)
        {
            return explicitSeed;
        }
        static std::random_device seedRd;
        static std::mt19937 seedGen(seedRd());
        uint32_t s = std::uniform_int_distribution<uint32_t>{}(seedGen);
        return s == 0 ? 1u : s; // never return the 0 sentinel
    }

    void VFXSceneRenderer::configureInstanceEmitter(VFXInstanceId id, VFXRuntimeInstance& instance,
                                                    services::VFXEmitterPriority priority, int maxParticlesCap)
    {
        // Reset allocation state so this works for both a freshly-built instance and a
        // revived dormant one (stale GPU/CPU fields cleared).
        instance.gpuDriven = false;
        instance.gpuEmitterIndex = UINT32_MAX;
        instance.gpuParticleOffset = 0;
        instance.gpuParticleCount = 0;
        instance.simulatesThisTick = false;
        instance.particleSystem.reset();

        if (gpuDrivenEnabled && gpuBufferManager)
        {
            bool allocated = false;

            // Try pool first for fast allocation
            if (emitterPool)
            {
                auto poolResult = emitterPool->acquire();
                if (poolResult.valid())
                {
                    instance.gpuDriven = true;
                    instance.gpuEmitterIndex = poolResult.emitterIndex;
                    instance.gpuParticleOffset = poolResult.particleOffset;
                    instance.gpuParticleCount = poolResult.particleCount;
                    instance.active = false;
                    allocated = true;
                }
            }

            // Fallback to direct allocation
            if (!allocated)
            {
                auto allocation = gpuBufferManager->allocateEmitter(
                    render::vfx::GPUVFXConstants::DEFAULT_PARTICLES_PER_EMITTER);

                if (allocation.emitterIndex == UINT32_MAX)
                {
                    // Try priority eviction: find lowest-priority emitter below this one's priority
                    VFXInstanceId evictId = findLowestPriorityInstance(priority);
                    if (evictId != 0)
                    {
                        vfLogInfo("Evicting lower-priority VFX instance {} to make room for new instance {}", evictId, id);
                        destroyInstance(evictId);
                        allocation = gpuBufferManager->allocateEmitter(
                            render::vfx::GPUVFXConstants::DEFAULT_PARTICLES_PER_EMITTER);
                    }
                }

                if (allocation.emitterIndex != UINT32_MAX)
                {
                    instance.gpuDriven = true;
                    instance.gpuEmitterIndex = allocation.emitterIndex;
                    instance.gpuParticleOffset = allocation.particleOffset;
                    instance.gpuParticleCount = allocation.particleCount;
                    instance.active = false;
                }
                else
                {
                    vfLogWarning("GPU allocation failed for VFX instance {}, using CPU fallback", id);
                }
            }

            if (instance.gpuDriven)
            {
                // VK-1453: honor a per-tier particle cap on the simulated count.
                if (maxParticlesCap > 0)
                {
                    instance.gpuParticleCount =
                        std::min(instance.gpuParticleCount, static_cast<uint32_t>(maxParticlesCap));
                }

                clearNewSlot(instance.gpuEmitterIndex);

                vfLogDebug("Created GPU-driven VFX instance {} with {} particles at offset {}",
                           id, instance.gpuParticleCount, instance.gpuParticleOffset);
            }
        }

        if (!instance.gpuDriven)
        {
            instance.particleSystem = std::make_unique<render::vfx::VFXParticleSystem>();
            instance.particleSystem->setEmitterConfig(instance.config);
            // VK-1460: apply the stable per-instance seed on the CPU fallback too (the
            // GPU path already feeds instance.seed via toGPUConfig). Without this,
            // spawnComboSeeded / explicit seeds are non-deterministic for CPU-simulated
            // effects — setSeed was otherwise only called in the preview controller.
            instance.particleSystem->setSeed(instance.seed);
            instance.active = false;
        }
    }

    void VFXSceneRenderer::clearNewSlot(uint32_t emitterIndex)
    {
        // The next recordComputeCommands does it. It clears the draw command of a slot that is in both draw sets.
        newSlots.insert(emitterIndex);
        liveDrawSlots.insert(emitterIndex);
        staleDrawSlots.insert(emitterIndex);
    }

    void VFXSceneRenderer::reviveDormantInstance(VFXRuntimeInstance& instance,
                                                 const VFXRuntimeParams& params,
                                                 const render::vfx::VFXEmitterConfig& baseConfig,
                                                 const vfx::VFXScalabilityLevel& level)
    {
        const VFXInstanceId id = instance.id;

        // Reset playback + transform state to a fresh spawn.
        instance.worldTransform = params.worldTransform;
        instance.prevWorldTransform = params.worldTransform;
        instance.emitterVelocity = glm::vec3(0.0f);
        instance.loop = params.loop;
        instance.entityId = params.entityId;
        instance.priority = params.priority;
        instance.cameraRelative = params.cameraRelative;
        instance.autoDestroy = params.autoDestroy;
        instance.poolable = params.poolable;
        instance.persistent = params.persistent;
        instance.assetPath = params.vfxAssetPath;
        instance.seed = pickInstanceSeed(params.seed);
        instance.injectedEmitterVelocity = params.injectedEmitterVelocity;

        instance.spawnAccumulator = 0.0f;
        instance.emissionTime = 0.0f;
        instance.firstFrame = true;
        instance.currentLOD = 0;
        instance.lodSpawnMultiplier = 1.0f;
        instance.lodBias = 0.0f;
        instance.burstClampWarned = false;
        instance.dormant = false;
        // VK-1503: a revived pooled one-shot starts unsuppressed (stale flag would
        // otherwise soft-stop the fresh spawn).
        instance.significanceEvicted = false;

        // Reset scalability-derived per-instance state, then re-apply for this spawn.
        instance.cullDistanceSqOverride = -1.0f;
        instance.updateInterval = 1;
        instance.updatePhase = 0;

        instance.config = baseConfig;
        if (params.startColorMultiplier.has_value())
            instance.config.startColor *= params.startColorMultiplier.value();
        if (params.startSizeMultiplier.has_value())
            instance.config.startSize *= params.startSizeMultiplier.value();
        instance.config.spawnRate *= level.spawnRateScale;
        if (level.cullDistance > 0.0f)
        {
            instance.cullDistanceSqOverride = level.cullDistance * level.cullDistance;
        }
        if (level.updateInterval > 1)
        {
            instance.updateInterval = level.updateInterval;
            instance.updatePhase = static_cast<int>(id % static_cast<uint32_t>(level.updateInterval));
        }

        configureInstanceEmitter(id, instance, params.priority, level.maxParticles);

        vfLogDebug("Revived dormant VFX instance {} for asset: {} (GPU: {})",
                   id, params.vfxAssetPath, instance.gpuDriven);
    }

    void VFXSceneRenderer::retireInstanceToDormant(VFXInstanceId id)
    {
        auto it = instances.find(id);
        if (it == instances.end())
        {
            return;
        }

        VFXRuntimeInstance& instance = it->second;

        // Distortion accounting mirrors destroyInstance; the count is re-incremented by
        // the pipeline-config path when the slot is revived, so it stays balanced.
        if (instance.config.distortionEnabled && activeDistortionCount > 0)
        {
            activeDistortionCount--;
        }

        // Release the GPU emitter slot through the same deferred-free path as a real
        // destroy, but keep the instance record around for later revival.
        if (instance.gpuDriven)
        {
            uint32_t emitterIdx = instance.gpuEmitterIndex;
            emitterIndexToInstanceId.erase(emitterIdx);

            if (emitterPool || gpuBufferManager)
            {
                pendingEmitterFrees.emplace_back(emitterIdx, frameNumber);
            }

            if (gpuMeshPipeline)
                gpuMeshPipeline->removeEmitter(emitterIdx);
            if (gpuRibbonPipeline)
                gpuRibbonPipeline->removeEmitter(emitterIdx);
        }

        // A retired parent takes its live sub-emitters with it (mirrors destroyInstance).
        std::vector<VFXInstanceId> subToDestroy;
        for (auto& sub : activeSubEmitters)
        {
            if (sub.parentId == id && !sub.finished)
            {
                sub.finished = true;
                subToDestroy.push_back(sub.subId);
            }
        }
        activeSubEmitters.erase(
            std::remove_if(activeSubEmitters.begin(), activeSubEmitters.end(),
                [](const SubEmitterInstance& s) { return s.finished; }),
            activeSubEmitters.end());
        for (auto subId : subToDestroy)
        {
            destroyInstance(subId);
        }

        // Mark dormant and clear the freed GPU/CPU allocation state.
        instance.dormant = true;
        instance.active = false;
        instance.gpuDriven = false;
        instance.gpuEmitterIndex = UINT32_MAX;
        instance.gpuParticleCount = 0;
        instance.particleSystem.reset();

        // Register with the dormant pool; if it is full, truly destroy the evicted oldest.
        VFXInstanceId evicted = instancePool.retain(id, instance.assetPath);
        if (evicted != 0)
        {
            destroyInstance(evicted);
        }
    }

    void VFXSceneRenderer::destroyInstance(VFXInstanceId id)
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            if (it->second.channelListener)
            {
                // The listener lives in exactly one of the two registries (keyed by assetPath);
                // erase the id-matched entry from whichever holds it (review #3).
                for (auto* registry : {&channelsByPath, &gpuChildChannelsByPath})
                {
                    auto channelIt = registry->find(it->second.assetPath);
                    if (channelIt != registry->end() && channelIt->second == id)
                        registry->erase(channelIt);
                }
                channelOrder.erase(std::remove(channelOrder.begin(), channelOrder.end(), id),
                                   channelOrder.end());
                if (channelOrder.empty())
                    channelRoundRobinStart = 0;
                else
                    channelRoundRobinStart %= channelOrder.size();

                // VK-1501: return this listener's GPU event->child ring region to the pool.
                if (it->second.gpuFastPathChild)
                    childRegionAllocator.release(it->second.assetPath);
            }

            // A dormant instance already released its distortion count when it was retired;
            // don't double-decrement when the pool later evicts and truly destroys it.
            if (!it->second.dormant && it->second.config.distortionEnabled && activeDistortionCount > 0)
                activeDistortionCount--;

            if (it->second.gpuDriven)
            {
                uint32_t emitterIdx = it->second.gpuEmitterIndex;
                emitterIndexToInstanceId.erase(emitterIdx);

                if (emitterPool)
                {
                    pendingEmitterFrees.emplace_back(emitterIdx, frameNumber);
                }
                else if (gpuBufferManager)
                {
                    pendingEmitterFrees.emplace_back(emitterIdx, frameNumber);
                }

                if (gpuMeshPipeline)
                    gpuMeshPipeline->removeEmitter(emitterIdx);
                if (gpuRibbonPipeline)
                    gpuRibbonPipeline->removeEmitter(emitterIdx);
            }

            instances.erase(it);

            std::vector<VFXInstanceId> subToDestroy;
            for (auto& sub : activeSubEmitters)
            {
                if (sub.parentId == id && !sub.finished)
                {
                    sub.finished = true;
                    subToDestroy.push_back(sub.subId);
                }
            }
            activeSubEmitters.erase(
                std::remove_if(activeSubEmitters.begin(), activeSubEmitters.end(),
                    [](const SubEmitterInstance& s) { return s.finished; }),
                activeSubEmitters.end());
            for (auto subId : subToDestroy)
            {
                destroyInstance(subId);
            }

            // When all instances are gone, fully reset GPU state for next Play cycle
            if (instances.empty())
            {
                activeSubEmitters.clear();
                pendingEmitterFrees.clear();
                if (emitterPool)
                {
                    emitterPool->reset();
                }
                if (gpuBufferManager)
                {
                    gpuBufferManager->resetParticleBufferClearedFlag();
                    gpuBufferManager->resetAllocator();
                }
                if (emitterPool && gpuBufferManager)
                {
                    emitterPool->warmUp();
                }
            }
        }
    }

    void VFXSceneRenderer::destroyAllInstances()
    {
        device.getLogicalDevice().waitIdle();

        activeSubEmitters.clear();
        pendingEmitterFrees.clear();
        activeDistortionCount = 0;
        instances.clear();
        emitterIndexToInstanceId.clear();
        channelsByPath.clear();
        gpuChildChannelsByPath.clear(); // review #3: GPU event->child registry
        channelOrder.clear();
        channelRoundRobinStart = 0;
        channelEmitSequence = 0;
        childRegionAllocator.reset(); // VK-1501: bulk clear bypasses per-listener region release
        configCache.clear();
        instancePool.clear();

        if (emitterPool)
        {
            emitterPool->reset();
        }

        if (gpuBufferManager)
        {
            gpuBufferManager->resetParticleBufferClearedFlag();
            gpuBufferManager->resetAllocator();
        }

        if (emitterPool && gpuBufferManager)
        {
            emitterPool->warmUp();
        }
    }

    std::vector<VFXInstanceId> VFXSceneRenderer::destroyTransientInstances()
    {
        // VK-1657: collect first, destroyInstance erases from the map. A parent's destroy also takes
        // its sub-emitters (non-persistent like it), so some collected ids are already gone when
        // reached; destroyInstance ignores those. Dormant records belong to the pool, not to a
        // creator, so they go too and the pool is emptied (its entries would all be stale).
        std::vector<VFXInstanceId> transientIds;
        transientIds.reserve(instances.size());
        for (const auto& [id, instance] : instances)
        {
            if (!instance.persistent || instance.dormant)
                transientIds.push_back(id);
        }

        for (VFXInstanceId id : transientIds)
        {
            destroyInstance(id);
        }
        instancePool.clear();

        return transientIds;
    }

    void VFXSceneRenderer::applyInstanceOverrides(VFXInstanceId id, const VFXEmitterOverrides& overrides)
    {
        auto it = instances.find(id);
        if (it == instances.end())
            return;

        auto& config = it->second.config;

        if (overrides.spawnRate.has_value())
            config.spawnRate = overrides.spawnRate.value();
        if (overrides.lifetime.has_value())
            config.lifetime = overrides.lifetime.value();
        if (overrides.startSize.has_value())
            config.startSize = overrides.startSize.value();
        if (overrides.startSpeed.has_value())
            config.startSpeed = overrides.startSpeed.value();
        if (overrides.stretchMultiplier.has_value())
            config.stretchMultiplier = overrides.stretchMultiplier.value();
        if (overrides.emitDirection.has_value())
            config.emitDirection = overrides.emitDirection.value();
        if (overrides.startColor.has_value())
            config.startColor = overrides.startColor.value();
        if (overrides.renderMode.has_value())
            config.renderMode = static_cast<render::vfx::VFXRenderMode>(overrides.renderMode.value());
        if (overrides.softParticleDistance.has_value())
            config.softParticleDistance = overrides.softParticleDistance.value();
        if (overrides.lightingInfluence.has_value())
            config.lightingInfluence = overrides.lightingInfluence.value();
        if (overrides.collisionEnabled.has_value())
            config.collisionEnabled = overrides.collisionEnabled.value();
        if (overrides.collisionLifetimeLoss.has_value())
            config.collisionLifetimeLoss = overrides.collisionLifetimeLoss.value();

        if (overrides.windDirection.has_value() || overrides.windStrength.has_value())
        {
            bool foundWind = false;
            for (auto& force : config.forces.forces)
            {
                if (auto* wind = std::get_if<::vfx::WindForceConfig>(&force))
                {
                    if (overrides.windDirection.has_value())
                        wind->direction = overrides.windDirection.value();
                    if (overrides.windStrength.has_value())
                        wind->strength = overrides.windStrength.value();
                    foundWind = true;
                    break;
                }
            }
            if (!foundWind)
            {
                ::vfx::WindForceConfig wind;
                if (overrides.windDirection.has_value())
                    wind.direction = overrides.windDirection.value();
                if (overrides.windStrength.has_value())
                    wind.strength = overrides.windStrength.value();
                config.forces.forces.push_back(wind);
            }
        }

        if (overrides.gravityStrength.has_value() || overrides.gravityDirection.has_value())
        {
            bool foundGravity = false;
            for (auto& force : config.forces.forces)
            {
                if (auto* gravity = std::get_if<::vfx::GravityForceConfig>(&force))
                {
                    if (overrides.gravityStrength.has_value())
                        gravity->strength = overrides.gravityStrength.value();
                    if (overrides.gravityDirection.has_value())
                        gravity->direction = overrides.gravityDirection.value();
                    foundGravity = true;
                    break;
                }
            }
            if (!foundGravity)
            {
                ::vfx::GravityForceConfig gravity;
                if (overrides.gravityDirection.has_value())
                    gravity.direction = overrides.gravityDirection.value();
                if (overrides.gravityStrength.has_value())
                    gravity.strength = overrides.gravityStrength.value();
                config.forces.forces.push_back(gravity);
            }
        }

        if (overrides.shapeDimensions.has_value())
        {
            config.shape.type = ::vfx::ShapeType::Box;
            config.shape.dimensions = glm::vec4(overrides.shapeDimensions.value(), 0.0f);
        }

        if (overrides.coneSpread.has_value())
            config.coneSpread = overrides.coneSpread.value();

        // VK-1657: blend mode and sort order also live in the pipelines' per-slot config (read when the
        // draws are recorded), so either one is re-pushed there. CPU-simulated instances still draw with
        // the CPU pipeline's one global flipbook blend (createInstance); their sortOrder is per instance.
        bool renderingConfigChanged = false;
        if (overrides.blendMode.has_value())
        {
            config.blendMode = static_cast<::vfx::VFXBlendMode>(
                std::clamp(overrides.blendMode.value(), 0, ::vfx::kBlendModeCount - 1));
            renderingConfigChanged = true;
        }
        if (overrides.sortOrder.has_value())
        {
            config.sortOrder = std::clamp(overrides.sortOrder.value(), ::vfx::kMinSortOrder, ::vfx::kMaxSortOrder);
            renderingConfigChanged = true;
        }
        if (renderingConfigChanged)
            pushEmitterRenderingConfig(it->second);

        // VK-1657: assigned, never accumulated, so re-applying the same overrides is idempotent. Folded
        // into the colours when the GPU config / LUT are rebuilt each frame (VFXColorTint.hpp).
        if (overrides.colorTint.has_value())
            config.colorTint = glm::max(overrides.colorTint.value(), glm::vec4(0.0f));

        // VK-1657: a CPU-fallback instance simulates from its particle system's own config copy, which
        // never saw the overrides before.
        if (it->second.particleSystem)
            it->second.particleSystem->setEmitterConfig(config);
    }

    void VFXSceneRenderer::setInstanceTransform(VFXInstanceId id, const glm::mat4& worldTransform)
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            it->second.worldTransform = worldTransform;
        }
    }

    void VFXSceneRenderer::playInstance(VFXInstanceId id)
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            if (it->second.gpuDriven)
            {
                it->second.firstFrame = true;
                it->second.active = true;
            }
            else if (it->second.particleSystem)
            {
                it->second.particleSystem->setPlaying(true);
                it->second.active = true;
            }
        }
    }

    void VFXSceneRenderer::stopInstance(VFXInstanceId id)
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            if (it->second.gpuDriven)
            {
                it->second.active = false;
            }
            else if (it->second.particleSystem)
            {
                it->second.particleSystem->setPlaying(false);
            }
        }
    }

    void VFXSceneRenderer::resetInstance(VFXInstanceId id)
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            if (it->second.gpuDriven)
            {
                it->second.spawnAccumulator = 0.0f;
                it->second.emissionTime = 0.0f;
                it->second.firstFrame = true;
                it->second.active = true;
            }
            else if (it->second.particleSystem)
            {
                it->second.particleSystem->reset();
                it->second.active = true;
            }
        }
    }

    bool VFXSceneRenderer::isInstancePlaying(VFXInstanceId id) const
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            if (it->second.gpuDriven)
            {
                return it->second.active;
            }
            else if (it->second.particleSystem)
            {
                return it->second.particleSystem->isPlaying();
            }
        }
        return false;
    }

    bool VFXSceneRenderer::isInstanceActive(VFXInstanceId id) const
    {
        auto it = instances.find(id);
        if (it != instances.end())
        {
            return it->second.active;
        }
        return false;
    }

    std::optional<VFXSceneRenderer::PlaybackState> VFXSceneRenderer::capturePlaybackState(VFXInstanceId id) const
    {
        auto it = instances.find(id);
        if (it == instances.end())
            return std::nullopt;

        const auto& inst = it->second;
        PlaybackState state;
        state.emissionTime = inst.emissionTime;
        state.spawnAccumulator = inst.spawnAccumulator;
        state.wasActive = inst.active;
        state.wasPlaying = inst.active && (inst.loop || inst.emissionTime < inst.config.lifetime);
        return state;
    }

    void VFXSceneRenderer::seekInstance(VFXInstanceId id, float emissionTime, float spawnAccumulator)
    {
        auto it = instances.find(id);
        if (it == instances.end())
            return;

        auto& inst = it->second;
        inst.emissionTime = emissionTime;
        inst.spawnAccumulator = spawnAccumulator;
        // The next tick starts at the transform it finds, not with a sweep from the last simulated one, which a new
        // instance does not have. It goes on from both values above.
        inst.firstFrame = true;
    }

    void VFXSceneRenderer::applySignificanceCap()
    {
        // Disabled (default): clear any stray suppression once, then no-op. Guarantees
        // byte-identical behavior with pre-VK-1503 when no scene-wide budget is set.
        if (significanceBudget == 0)
        {
            if (significanceCapWasActive)
            {
                for (auto& [id, instance] : instances)
                    instance.significanceEvicted = false;
                significanceCapWasActive = false;
            }
            return;
        }
        significanceCapWasActive = true;

        // Gather the live GPU population. distanceSq matches isEmitterDistanceCulled
        // (emitter pos = worldTransform[3], no sqrt). Structurally-protected effects
        // (loops / attached / camera-relative / channel listeners / Critical priority)
        // are never evicted; only fire-and-forget one-shots are, so the existing reap
        // loop finalises them once their particles drain.
        significanceScratch.clear();
        for (auto& [id, instance] : instances)
        {
            if (!instance.gpuDriven || !instance.active || instance.dormant)
                continue;

            const glm::vec3 emitterPos = glm::vec3(instance.worldTransform[3]);
            const glm::vec3 diff = emitterPos - currentCameraPos;
            const float distSq = glm::dot(diff, diff);

            const bool evictable =
                instance.autoDestroy && !instance.loop && !instance.cameraRelative &&
                !instance.channelListener &&
                instance.priority != services::VFXEmitterPriority::Critical;

            vfx::VFXSignificanceCandidate cand;
            cand.id = id;
            cand.score = vfx::significanceScore(instance.config.significance, distSq);
            cand.evictable = evictable;
            cand.currentlyEvicted = instance.significanceEvicted;
            significanceScratch.push_back(cand);
        }

        // Clamped: a budget above INT_MAX would turn negative and switch the cap off.
        constexpr uint32_t maxBudget = static_cast<uint32_t>(std::numeric_limits<int>::max());
        vfx::selectSignificanceEvictions(significanceScratch,
                                         static_cast<int>(std::min(significanceBudget, maxBudget)),
                                         vfx::kSignificanceHysteresis,
                                         significanceEvictScratch);

        uint32_t evicted = 0;
        for (size_t i = 0; i < significanceScratch.size(); ++i)
        {
            const bool ev = significanceEvictScratch[i] != 0;
            auto it = instances.find(significanceScratch[i].id);
            if (it != instances.end())
                it->second.significanceEvicted = ev;
            if (ev)
                ++evicted;
        }
        significanceEvictedThisFrame = evicted;

        if (evicted > 0 &&
            vfx::VFXRuntimeDiagnostics::instance().report(
                "VFX significance",
                "live-instance budget saturated; least-significant one-shots soft-stopped"))
        {
            vfLogWarning("VFX significance cap saturated: {} instance(s) soft-stopped (budget {})",
                         evicted, significanceBudget);
        }
    }

    void VFXSceneRenderer::update(float deltaTime)
    {
        // VK-1453: per-frame cull/throttle counters, reported via getBudgetStats.
        culledEmittersThisFrame = 0;
        throttledEmittersThisFrame = 0;
        // VK-1503: reset here so it stays 0 when the cap is disabled or on the CPU path;
        // applySignificanceCap() (inside updateGPU) sets it to the evicted count when active.
        significanceEvictedThisFrame = 0;

        processPendingEmitterFrees();

        // VK-1481: advance the shared bindless table's deferred-teardown clock (same frame counter
        // as pendingEmitterFrees; releases issued this frame retire against this value).
        if (bindlessTextures)
            bindlessTextures->tick(frameNumber);

        noiseTime += deltaTime;
        if (gpuDrivenEnabled)
        {
            updateGPU(deltaTime);
        }
        else
        {
            updateCPU(deltaTime);
        }

        // Fire-and-forget instances: destroy once emission is done and the
        // longest-lived particles have expired (same margin as sub-emitters)
        std::vector<VFXInstanceId> finishedAutoDestroy;
        for (const auto& [id, instance] : instances)
        {
            if (instance.autoDestroy && !instance.loop && instance.active &&
                instance.emissionTime >= instance.config.lifetime * 2.0f)
            {
                finishedAutoDestroy.push_back(id);
            }
        }
        for (VFXInstanceId id : finishedAutoDestroy)
        {
            // VK-1453: poolable fire-and-forget effects are retired to the dormant pool
            // (cheap reuse by a later spawn of the same asset) instead of destroyed.
            auto it = instances.find(id);
            if (it != instances.end() && it->second.poolable && !it->second.assetPath.empty())
            {
                retireInstanceToDormant(id);
            }
            else
            {
                destroyInstance(id);
            }
        }

        frameNumber++;

        if (gpuBufferManager)
        {
            gpuBufferManager->advanceFrame();
        }
    }

    std::vector<VFXSceneRenderer::VFXProxyLight> VFXSceneRenderer::getActiveProxyLights() const
    {
        constexpr size_t MAX_PROXY_LIGHTS = 64;

        std::vector<VFXProxyLight> lights;
        for (const auto& [id, instance] : instances)
        {
            // A channel has no single representative world origin; request positions
            // are GPU-only, so an origin proxy light would be actively misleading.
            if (!instance.active || instance.channelListener || !instance.config.lightEmissionEnabled)
                continue;
            if (lights.size() >= MAX_PROXY_LIGHTS)
                break;

            VFXProxyLight light;
            light.position = glm::vec3(instance.worldTransform[3]);
            light.color = glm::vec3(instance.config.startColor) * glm::vec3(instance.config.colorTint); // VK-1657
            light.intensity = instance.config.lightEmissionIntensity;
            light.radius = instance.config.lightEmissionRadius;

            // One-shot effects decay their light over the instance lifetime
            if (!instance.loop && instance.config.lifetime > 0.0f)
            {
                float fade = 1.0f - std::clamp(
                    instance.emissionTime / (instance.config.lifetime * 2.0f), 0.0f, 1.0f);
                light.intensity *= fade;
                if (light.intensity <= 0.01f)
                    continue;
            }

            lights.push_back(light);
        }
        return lights;
    }

    void VFXSceneRenderer::processPendingEmitterFrees()
    {
        if (!gpuBufferManager || pendingEmitterFrees.empty())
        {
            return;
        }

        auto it = pendingEmitterFrees.begin();
        while (it != pendingEmitterFrees.end())
        {
            uint32_t emitterIndex = it->first;
            uint32_t destroyedFrame = it->second;

            uint32_t framesPassed = frameNumber - destroyedFrame;
            if (framesPassed >= FRAMES_BEFORE_FREE)
            {
                if (emitterPool)
                {
                    emitterPool->release(emitterIndex);
                }
                else
                {
                    gpuBufferManager->freeEmitter(emitterIndex);
                }
                it = pendingEmitterFrees.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void VFXSceneRenderer::updateCPU(float deltaTime)
    {
        for (auto& [id, instance] : instances)
        {
            if (instance.gpuDriven)
            {
                continue;
            }

            if (instance.particleSystem && instance.active)
            {
                instance.particleSystem->update(deltaTime);

                if (!instance.loop)
                {
                    size_t activeCount = instance.particleSystem->getActiveParticleCount();
                    if (activeCount == 0 && !instance.particleSystem->isPlaying())
                    {
                        instance.active = false;
                    }
                }
            }
        }
    }

    void VFXSceneRenderer::setCamera(const services::VFXCameraParams& camera)
    {
        currentView = camera.view;
        currentProjection = camera.projection;
        currentCameraPos = camera.cameraPos;
        currentTime = camera.time;

        extractFrustumPlanes(currentProjection * currentView);

        if (cpuPipeline && cpuPipeline->isInitialized())
        {
            cpuPipeline->updateCameraUBO(camera.view, camera.projection, camera.cameraPos, camera.time);
        }

        if (gpuRenderPipeline && gpuRenderPipeline->isInitialized())
        {
            gpuRenderPipeline->updateCameraUBO(camera.view, camera.projection, camera.cameraPos,
                                               camera.time, camera.nearPlane, camera.farPlane);
        }

        if (gpuMeshPipeline && gpuMeshPipeline->isInitialized())
        {
            gpuMeshPipeline->updateCameraUBO(camera.view, camera.projection, camera.cameraPos,
                                             camera.time, camera.nearPlane, camera.farPlane);
        }

        if (gpuRibbonPipeline && gpuRibbonPipeline->isInitialized())
        {
            gpuRibbonPipeline->updateCameraUBO(camera.view, camera.projection, camera.cameraPos,
                                               camera.time, camera.nearPlane, camera.farPlane);
        }

        // VK-1502: the sim compute reads the same camera to project particles against last-frame depth.
        if (gpuComputePipeline && gpuComputePipeline->isInitialized())
        {
            gpuComputePipeline->updateCameraUBO(camera.view, camera.projection, camera.cameraPos,
                                                camera.time, camera.nearPlane, camera.farPlane);
        }
    }

    bool VFXSceneRenderer::needsPrevFrameDepth() const
    {
        for (const auto& [id, instance] : instances)
        {
            if (instance.config.depthCollisionEnabled)
                return true;
        }
        return false;
    }

    void VFXSceneRenderer::setPrevFrameDepth(const std::vector<vk::ImageView>& slots, uint32_t readSlot, bool active)
    {
        if (!gpuComputePipeline || !gpuComputePipeline->isInitialized())
            return;

        // Empty slots => bind the fallback (during ramp-up, or when depth collision is inactive).
        std::array<vk::ImageView, core::MAX_FRAMES_IN_FLIGHT> views{};
        for (uint32_t i = 0; i < core::MAX_FRAMES_IN_FLIGHT && i < slots.size(); ++i)
            views[i] = slots[i];

        gpuComputePipeline->setPrevFrameDepthImages(views);
        gpuComputePipeline->setDepthCollisionState(readSlot, active);
    }

    void VFXSceneRenderer::setSceneDepthImageView(vk::ImageView depthView)
    {
        if (gpuRenderPipeline && gpuRenderPipeline->isInitialized())
        {
            gpuRenderPipeline->setSceneDepthImageView(depthView);
        }

        if (gpuMeshPipeline && gpuMeshPipeline->isInitialized())
        {
            gpuMeshPipeline->setSceneDepthImageView(depthView);
        }

        if (gpuRibbonPipeline && gpuRibbonPipeline->isInitialized())
        {
            gpuRibbonPipeline->setSceneDepthImageView(depthView);
        }

        if (gpuDistortionPipeline && gpuDistortionPipeline->isInitialized())
        {
            gpuDistortionPipeline->setSceneDepthImageView(depthView);
        }
    }

    void VFXSceneRenderer::recordDrawCommands(vk::CommandBuffer cmd)
    {
        if (!initialized)
        {
            return;
        }

        if (gpuDrivenEnabled)
        {
            recordGPUDrawCommands(cmd);
        }

        recordCPUDrawCommands(cmd);
    }

    bool VFXSceneRenderer::hasDistortionEmitters() const
    {
        return activeDistortionCount > 0;
    }

    void VFXSceneRenderer::recordDistortionDrawCommands(vk::CommandBuffer cmd)
    {
        if (!gpuDistortionPipeline || !gpuDistortionPipeline->isInitialized() || !gpuBufferManager)
            return;

        uint32_t maxEmitters = gpuBufferManager->getMaxEmitters();
        std::vector<bool> distortionFlags(maxEmitters, false);
        bool anyEnabled = false;

        for (const auto& [id, instance] : instances)
        {
            if (instance.gpuDriven && instance.active && instance.config.distortionEnabled
                && instance.gpuEmitterIndex < maxEmitters)
            {
                distortionFlags[instance.gpuEmitterIndex] = true;
                anyEnabled = true;
            }
        }

        if (!anyEnabled)
            return;

        gpuDistortionPipeline->updateCameraUBO(currentView, currentProjection,
            currentCameraPos, currentTime);

        gpuDistortionPipeline->recordCommandsInline(
            cmd,
            gpuBufferManager->getDrawCommandBuffer(),
            maxEmitters,
            distortionFlags,
            gpuBufferManager->getCurrentFrameIndex());
    }

    void VFXSceneRenderer::recordCPUDrawCommands(vk::CommandBuffer cmd)
    {
        if (!cpuPipeline || !cpuPipeline->isInitialized())
        {
            return;
        }

        collectAllParticleInstances();

        if (collectedInstances.empty())
        {
            return;
        }

        cpuPipeline->setParticleInstances(collectedInstances);
        cpuPipeline->recordCommandsInline(cmd);
    }

    void VFXSceneRenderer::collectAllParticleInstances()
    {
        collectedInstances.clear();

        // VK-1471: flatten CPU-sim emitters in ascending sortOrder so a higher-sortOrder
        // emitter's particles land later in the merged instanced draw (drawn on top).
        // Gathered in the map's current traversal order, so an all-default (0) set is a
        // stable no-op and reproduces today's order.
        std::vector<::vfx::VFXDrawOrderEntry> drawOrder;
        std::vector<const VFXRuntimeInstance*> liveInstances;
        drawOrder.reserve(instances.size());
        liveInstances.reserve(instances.size());

        for (const auto& [id, instance] : instances)
        {
            if (instance.gpuDriven)
            {
                continue;
            }

            if (!instance.particleSystem || !instance.active)
            {
                continue;
            }

            drawOrder.push_back({static_cast<uint32_t>(liveInstances.size()), instance.config.sortOrder});
            liveInstances.push_back(&instance);
        }

        ::vfx::stableSortDrawOrder(drawOrder);

        for (const auto& drawEntry : drawOrder)
        {
            const VFXRuntimeInstance& instance = *liveInstances[drawEntry.index];

            auto particleData = instance.particleSystem->getInstanceData();

            for (auto& particle : particleData)
            {
                glm::vec4 worldPos = instance.worldTransform * glm::vec4(particle.worldPosition, 1.0f);
                particle.worldPosition = glm::vec3(worldPos);
            }

            collectedInstances.insert(collectedInstances.end(), particleData.begin(), particleData.end());
        }
    }

    VFXSceneRenderer::VFXBudgetStats VFXSceneRenderer::getBudgetStats() const
    {
        VFXBudgetStats stats{};

        if (gpuBufferManager)
        {
            stats.activeEmitters = gpuBufferManager->getActiveEmitterCount();
            stats.maxEmitters = gpuBufferManager->getMaxEmitters();
            stats.allocatedParticles = gpuBufferManager->getAllocatedParticleCount();
            stats.maxParticles = gpuBufferManager->getMaxParticles();
            stats.fragmentationPercent = gpuBufferManager->getFragmentationPercent();
        }

        for (const auto& [id, instance] : instances)
        {
            if (instance.gpuDriven && instance.active && instance.currentLOD < 4)
            {
                stats.lodCounts[instance.currentLOD]++;
            }
        }

        if (emitterPool)
        {
            stats.poolWarmSlots = emitterPool->getWarmSlotCount();
            stats.poolUsedSlots = emitterPool->getUsedSlotCount();
            stats.poolTotalSlots = emitterPool->getTotalSlotCount();
        }

        // VK-1453 (Phase 4)
        stats.culledEmitters = culledEmittersThisFrame;
        stats.throttledEmitters = throttledEmittersThisFrame;
        stats.vfxCullDistance = std::sqrt(maxVFXDistSq);
        stats.eventsThisFrame = lastFrameEventCount;
        stats.rawEventsThisFrame = lastFrameRawEventCount;
        stats.eventBudget = render::vfx::GPUVFXConstants::MAX_VFX_EVENTS_PER_FRAME;
        stats.eventsDropped = lastFrameRawEventCount > render::vfx::GPUVFXConstants::MAX_VFX_EVENTS_PER_FRAME;
        stats.channelListeners = static_cast<uint32_t>(channelOrder.size());
        stats.channelRawRequests = channelRawRequestsThisFrame;
        stats.channelAcceptedRequests = channelAcceptedRequestsThisFrame;
        stats.channelRingDroppedRequests = channelRingDroppedThisFrame;
        stats.channelParticleDroppedRequests = channelParticleDroppedThisFrame;
        stats.channelRequestBudget = render::vfx::GPUVFXConstants::MAX_SPAWN_REQUESTS;

        // VK-1503 (M4 slice-c) — significance cap.
        stats.evictedInstances = significanceEvictedThisFrame;
        stats.maxLiveInstances = significanceBudget;

        return stats;
    }

    VFXSceneRenderer::VFXCullState VFXSceneRenderer::getCullState() const
    {
        VFXCullState state;
        state.valid = frustumPlanesValid;
        state.viewProj = currentProjection * currentView;
        state.cameraPos = currentCameraPos;
        state.distanceCullEnabled = distanceCullingEnabled;
        state.maxDrawDistance = std::sqrt(maxVFXDistSq);
        return state;
    }

    std::vector<VFXSceneRenderer::VFXInstanceDebugInfo> VFXSceneRenderer::getInstanceDebugInfo() const
    {
        std::vector<VFXInstanceDebugInfo> out;
        out.reserve(instances.size());

        for (const auto& [id, instance] : instances)
        {
            if (instance.dormant)
                continue; // dormant (pooled) instances are inert — not shown

            const auto& cfg = instance.config;

            // Symmetric extents from the same conservative radius the frustum cull uses.
            float maxDim = glm::max(glm::max(
                std::abs(cfg.shape.dimensions.x),
                std::abs(cfg.shape.dimensions.y)),
                std::abs(cfg.shape.dimensions.z));
            float radius = std::max(cfg.lifetime * cfg.startSpeed, maxDim) + 5.0f;

            VFXInstanceDebugInfo info;
            info.id = id;
            info.worldPosition = glm::vec3(instance.worldTransform[3]);
            info.extents = glm::vec3(radius);
            info.inFrustum = isEmitterInFrustum(instance);
            info.lod = instance.currentLOD;
            info.particleCount = instance.gpuParticleCount;
            info.priority = static_cast<uint8_t>(instance.priority);
            out.push_back(info);
        }
        return out;
    }

    std::vector<services::VFXInstanceRow> VFXSceneRenderer::getInstanceRows() const
    {
        std::vector<services::VFXInstanceRow> out;
        out.reserve(instances.size());

        for (const auto& [id, instance] : instances)
        {
            if (instance.dormant)
                continue;

            services::VFXInstanceRow row;
            row.id = id;
            row.assetPath = instance.assetPath;
            row.entityId = instance.entityId;
            row.worldPosition = glm::vec3(instance.worldTransform[3]);
            row.particleCount = instance.gpuParticleCount;
            row.lod = instance.currentLOD;
            row.priority = instance.priority;
            row.active = instance.active;
            row.loop = instance.loop;
            row.persistent = instance.persistent;
            row.significanceEvicted = instance.significanceEvicted;
            row.inFrustum = isEmitterInFrustum(instance);
            out.push_back(std::move(row));
        }
        return out;
    }

    VFXSceneRenderer::VFXLODConfig VFXSceneRenderer::getLODConfig() const
    {
        return {LOD0_DIST, LOD1_DIST, LOD2_DIST, LOD_TRANSITION_ZONE};
    }

    void VFXSceneRenderer::setLODConfig(const VFXLODConfig& config)
    {
        LOD0_DIST = config.lod0Distance;
        LOD1_DIST = config.lod1Distance;
        LOD2_DIST = config.lod2Distance;
        LOD_TRANSITION_ZONE = config.transitionZone;
    }

    size_t VFXSceneRenderer::getTotalParticleCount() const
    {
        size_t total = 0;
        for (const auto& [id, instance] : instances)
        {
            if (!instance.active)
            {
                continue;
            }

            if (instance.gpuDriven)
            {
                total += instance.gpuParticleCount;
            }
            else if (instance.particleSystem)
            {
                total += instance.particleSystem->getActiveParticleCount();
            }
        }
        return total;
    }
}
