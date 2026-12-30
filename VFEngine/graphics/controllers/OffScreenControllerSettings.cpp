#include "OffScreenController.hpp"
#include "../core/VulkanContext.hpp"
#include "../core/SwapChain.hpp"
#include "../core/AsyncComputeManager.hpp"
#include "../core/ThreadCommandPoolManager.hpp"
#include "../core/Device.hpp"
#include "../render/OffScreenViewPort.hpp"
#include "../render/RenderPassHandler.hpp"
#include "../render/gpudriven/GPUDrivenRenderer.hpp"
#include "../render/shadow/ShadowSystem.hpp"
#include "../render/upscaling/UpscaleManager.hpp"
#include "../render/upscaling/FrameGenDecision.hpp"
#include "../render/postprocess/PostProcessPipeline.hpp"
#include "../render/volumetric/VolumetricFogComposite.hpp"
#include "offscreen/CullingStatsCollector.hpp"
#include "offscreen/CameraController.hpp"
#include "offscreen/SceneBVHManager.hpp"
#include "offscreen/LightBVHManager.hpp"
#include "types/RenderSettings.hpp"
#include "print/Log.hpp"
#include "../../services/providers/render/IBillboardRenderProvider.hpp"

namespace controllers
{
    services::CullingDebugStats OffScreenController::getCullingStats() const
    {
        return statsCollector->collect(offScreen->getRenderPassHandler(), bvhManager.get(), lightBvhManager.get());
    }

    services::TerrainDrawHealth OffScreenController::getTerrainDrawHealth() const
    {
        services::TerrainDrawHealth health;
        health.silentDispatchLimit = render::gpudriven::TerrainDrawCanary::kSilentDispatchLimit;

        auto* renderHandler = offScreen->getRenderPassHandler();
        auto* gpuDriven = renderHandler ? renderHandler->getGPUDrivenRenderer() : nullptr;
        const auto* canary = gpuDriven ? gpuDriven->getTerrainDrawCanary() : nullptr;
        if (!canary) return health;

        health.available = true;
        health.mainViewHeartbeat = canary->getLastHeartbeat();
        health.silentDispatches = canary->getSilentDispatches();
        health.alarm = canary->isAlarmRaised();
        return health;
    }

    void OffScreenController::applyShadowSettings(const types::RenderSettings& settings)
    {
        // Cache so the settings re-apply once the renderer/shadow system finishes initializing.
        // Scene load fires this before init; without the retry, shadow quality + culling are
        // silently dropped and the renderer runs on defaults until the user hits Apply manually.
        pendingRenderSettings = settings;
        hasPendingRenderSettings = !applyRenderSettingsInternal(settings);
    }

    void OffScreenController::retryPendingRenderSettings()
    {
        if (!hasPendingRenderSettings) return;
        if (applyRenderSettingsInternal(pendingRenderSettings))
            hasPendingRenderSettings = false;
    }

    bool OffScreenController::applyRenderSettingsInternal(const types::RenderSettings& settings)
    {
        // VK-1531: forward the dynamic-resolution config on every apply — independent of the
        // renderer-ready retry below — so the per-frame controller in OffScreenViewPort always
        // reflects the current settings even before the GPU-driven renderer is initialized.
        offScreen->setDynamicResolutionSettings(settings.dynamicResolution);

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return false;

        auto* gpuDriven = renderHandler->getGPUDrivenRenderer();
        if (!gpuDriven) return false;

        auto* shadowSystem = gpuDriven->getShadowSystem();
        // Shadow quality/pages only take effect once the system is initialized; otherwise
        // ShadowSystem::applyRenderSettings early-outs and we must retry next frame.
        const bool shadowReady = shadowSystem && shadowSystem->isInitialized();
        if (shadowSystem)
            shadowSystem->applyRenderSettings(settings);

        auto* lightBufferManager = gpuDriven->getLightBufferManager();
        if (lightBufferManager)
            lightBufferManager->setShadowIntensity(settings.shadows.shadowIntensity);

        gpuDriven->applyRTShadowSettings(settings.rtShadows);

        gpuDriven->setShadowCullEnabled(settings.shadows.perViewCulling); // VK-1479 B1 (default OFF)

        gpuDriven->setFrustumCullingEnabled(settings.culling.frustumCullingEnabled);
        gpuDriven->setOcclusionCullingEnabled(settings.culling.occlusionCullingEnabled);
        gpuDriven->setLODSelectionEnabled(settings.culling.lodSelectionEnabled);
        gpuDriven->setMeshletFrustumCullingEnabled(settings.culling.meshletFrustumCullingEnabled);
        gpuDriven->setMeshletBackfaceCullingEnabled(settings.culling.meshletBackfaceCullingEnabled);
        gpuDriven->setMeshletOcclusionCullingEnabled(settings.culling.meshletOcclusionCullingEnabled);
        gpuDriven->setTerrainFrustumCullingEnabled(settings.culling.terrainFrustumCullingEnabled);
        gpuDriven->setTerrainMeshletCullingEnabled(settings.culling.terrainMeshletCullingEnabled);
        gpuDriven->setLODCrossfadeEnabled(settings.culling.lodCrossfadeEnabled);
        gpuDriven->setGlobalLodBias(settings.culling.globalLodBias);

        gpuDriven->setDistanceCullingEnabled(settings.distanceCulling.enabled);
        using namespace render::gpudriven::ObjectCategory;
        gpuDriven->setCategoryDistance(StaticMesh, settings.distanceCulling.staticMeshDistance);
        gpuDriven->setCategoryDistance(Terrain, settings.distanceCulling.terrainDistance);
        gpuDriven->setCategoryDistance(Foliage, settings.distanceCulling.foliageDistance);
        gpuDriven->setCategoryDistance(VFX, settings.distanceCulling.vfxDistance);
        gpuDriven->setCategoryDistance(Decals, settings.distanceCulling.decalDistance);
        gpuDriven->setCategoryDistance(Billboard, settings.distanceCulling.billboardDistance);
        gpuDriven->setCategoryDistance(Water, settings.distanceCulling.waterDistance);
        gpuDriven->setShadowDistanceMultiplier(settings.distanceCulling.shadowDistanceMultiplier);

        renderHandler->setVFXDistanceCullingEnabled(settings.distanceCulling.enabled);
        renderHandler->setVFXDrawDistance(settings.distanceCulling.vfxDistance);
        renderHandler->setBillboardDistanceCullingEnabled(settings.distanceCulling.enabled);
        renderHandler->setBillboardDrawDistance(settings.distanceCulling.billboardDistance);
        renderHandler->setTerrainDistanceCullingEnabled(settings.distanceCulling.enabled);
        renderHandler->setTerrainDrawDistance(settings.distanceCulling.terrainDistance);
        renderHandler->setFoliageDensityScale(settings.distanceCulling.foliageDensityScale); // VK-1582

        renderHandler->setWBOITEnabled(settings.transparency.wboitEnabled);

        gpuDriven->setTerrainRenderingEnabled(settings.terrain.enabled);
        gpuDriven->setTerrainLODBias(settings.terrain.lodBias);
        gpuDriven->setTerrainErrorThreshold(settings.terrain.errorThreshold);
        gpuDriven->setTerrainTextureScale(settings.terrain.textureScale);
        gpuDriven->setTerrainRenderLayer(settings.terrain.renderLayer);
        gpuDriven->setTerrainCastShadows(settings.terrain.castShadows);
        gpuDriven->setTerrainDetailMaps(settings.terrain.detailMaps);
        gpuDriven->setWaterRenderLayer(settings.water.renderLayer);

        gpuDriven->applyVirtualTextureSettings(settings.virtualTexture); // VK-1209 (default OFF)

        return shadowReady;
    }

    services::ShadowStats OffScreenController::getShadowStats() const
    {
        services::ShadowStats stats{};

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return stats;

        auto* gpuDriven = renderHandler->getGPUDrivenRenderer();
        if (!gpuDriven) return stats;

        auto* shadowSystem = gpuDriven->getShadowSystem();
        if (!shadowSystem) return stats;

        stats.atlasWidth = render::shadow::vsm::PHYSICAL_POOL_DIM;
        stats.atlasHeight = render::shadow::vsm::PHYSICAL_POOL_DIM;
        stats.atlasUtilization = shadowSystem->getPoolUtilization();
        stats.activeShadowCasters = shadowSystem->getActiveShadowCasterCount();
        stats.activeShadowViews = shadowSystem->getActiveShadowViewCount();
        stats.pointLightCount = static_cast<uint32_t>(shadowSystem->getPointShadowViews().size());
        stats.spotLightCount = static_cast<uint32_t>(shadowSystem->getSpotShadowViews().size());
        stats.pointResolution = render::shadow::vsm::PAGE_SIZE;

        auto cacheStats = shadowSystem->getShadowCacheStats();
        stats.totalStaticLights = cacheStats.totalStaticLights;
        stats.cachedShadowMaps = cacheStats.cachedShadowMaps;
        stats.renderedThisFrame = cacheStats.renderedThisFrame;
        stats.skippedThisFrame = cacheStats.skippedThisFrame;
        stats.totalPages = cacheStats.totalPages;
        stats.renderedPages = cacheStats.renderedPages;
        stats.cachedPages = cacheStats.cachedPages;
        stats.staticPagesRendered = cacheStats.staticPagesRendered;
        stats.dynamicPagesRendered = cacheStats.dynamicPagesRendered;
        stats.tileCopiesThisFrame = cacheStats.tileCopiesThisFrame;
        stats.dynamicTilesAllocated = cacheStats.dynamicTilesAllocated;

        // beginFrame returns before it resets these counters while shadows are off, so they would be stale.
        if (shadowSystem->isShadowsEnabled())
        {
            const auto streaming = shadowSystem->getPageStreamingStats();
            stats.pagesAllocatedThisFrame = streaming.allocated;
            stats.pagesEvictedThisFrame = streaming.evicted;
            stats.pendingPages = streaming.pending;
        }

        auto perLight = shadowSystem->getPerLightStats();
        stats.perLightInfo.reserve(perLight.size());
        for (const auto& pl : perLight)
        {
            services::PerLightShadowInfo info;
            info.entityId = pl.entityId;
            info.type = pl.type;
            info.pagesAllocated = pl.pagesAllocated;
            info.pagesDirty = pl.pagesDirty;
            info.pagesCached = pl.pagesCached;
            stats.perLightInfo.push_back(info);
        }

        return stats;
    }

    types::RTShadowStats OffScreenController::getRTShadowStats() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return {};

        auto* gpuDriven = renderHandler->getGPUDrivenRenderer();
        if (!gpuDriven) return {};

        return gpuDriven->getRTShadowStats();
    }

    services::GPUPipelineStatus OffScreenController::getGPUPipelineStatus() const
    {
        services::GPUPipelineStatus s;
        s.asyncComputeEnabled = false;
        s.parallelShadowRecording = false;
        s.parallelSceneRecording = false;
        s.asyncComputeQueueFamily = 0;
        s.shadowRecordingUs = 0.0f;
        s.shadowTileCount = 0;
        s.shadowThreadsUsed = 0;
        s.sceneRecordingUs = 0.0f;
        s.sceneSecondaryCount = 0;
        s.workerThreadCount = 0;

        if (asyncComputeManager)
        {
            s.asyncComputeEnabled = asyncComputeManager->isEnabled();
            if (s.asyncComputeEnabled)
                s.asyncComputeQueueFamily = device.getQueueFamilyIndices().asyncComputeFamily.value_or(0);
        }

        if (sceneThreadPoolManager)
        {
            uint32_t tc = sceneThreadPoolManager->getThreadCount();
            s.parallelSceneRecording = tc > 1;
            s.workerThreadCount = tc;
        }

        auto* rh = offScreen ? offScreen->getRenderPassHandler() : nullptr;
        if (rh)
        {
            s.sceneRecordingUs = rh->getLastSceneRecordingUs();
            s.sceneSecondaryCount = rh->getLastSceneSecondaryCount();

            if (rh->isGPUDrivenRendererInitialized())
            {
                auto* gpu = rh->getGPUDrivenRenderer();
                if (gpu)
                {
                    auto* shadow = gpu->getShadowSystem();
                    if (shadow)
                    {
                        auto ss = shadow->getShadowRecordingStats();
                        s.parallelShadowRecording = ss.usedParallel;
                        s.shadowRecordingUs = ss.recordingUs;
                        s.shadowTileCount = ss.tileCount;
                        s.shadowThreadsUsed = ss.threadsUsed;
                    }
                }
            }
        }

        return s;
    }

    void OffScreenController::applyPostProcessSettings(const postprocess::PostProcessSettings& settings)
    {
        currentPostProcessSettings = settings;
        // Scene load applies before the GPU-driven renderer is initialized; render() retries.
        hasPendingVolumetricFog = !applyVolumetricFogInternal(settings.volumetricFog);

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* pipeline = renderHandler->getPostProcessPipeline();
        if (pipeline)
            pipeline->applySettings(settings);

        // Apply upscale settings to the UpscaleManager on the Device
        auto* upscaleManager = device.getUpscaleManager();
        if (upscaleManager)
        {
            bool wasActive = upscaleManager->isActive();
            auto prevQuality = upscaleManager->getResolutionManager().getQualityMode();

            // Always pass display extent so ResolutionManager computes render res correctly
            auto displayExtent = swapChain.getDisplayExtent();
            upscaleManager->applySettings(settings.upscale, displayExtent.width, displayExtent.height);

            bool isActive = upscaleManager->isActive();
            auto newQuality = upscaleManager->getResolutionManager().getQualityMode();

            bool stateChanged = wasActive != isActive;
            bool qualityChanged = wasActive && isActive && prevQuality != newQuality;

            if (stateChanged || qualityChanged)
            {
                if (isActive)
                {
                    auto renderRes = upscaleManager->getResolutionManager().getRenderResolution();
                    swapChain.setRenderExtentOverride(renderRes);
                }
                else
                {
                    swapChain.setRenderExtentOverride({0, 0});
                }

                device.getLogicalDevice().waitIdle();
                offScreen->recreate();
                offScreen->setUpscaleResourcesDirty(true);

                // Reset temporal accumulation on next upscale frame
                if (auto* rh = offScreen->getRenderPassHandler())
                    rh->resetUpscaleFirstFrame();

                // Re-apply DLSS options after recreation so Streamline refreshes its internal state
                if (isActive)
                {
                    auto freshDisplayExtent = swapChain.getDisplayExtent();
                    upscaleManager->applySettings(settings.upscale, freshDisplayExtent.width, freshDisplayExtent.height);
                }
            }

            // Frame Generation runs only on top of DLSS SR. VK-1810: it is switched off whenever DLSS SR is not
            // active, not only when its own checkbox is cleared, and comes back when DLSS SR does.
            bool dlssSRActive = upscaleManager->isActive() &&
                                upscaleManager->getActiveMode() == postprocess::UpscaleMode::DLSS;
            switch (render::upscaling::frameGenActionFor(settings.frameGen.enabled, dlssSRActive,
                                                          upscaleManager->isFrameGenActive()))
            {
            case render::upscaling::FrameGenAction::Apply:
            {
                auto dispExtent = swapChain.getDisplayExtent();
                auto renRes = upscaleManager->getResolutionManager().getRenderResolution();
                upscaleManager->applyFrameGenSettings(settings.frameGen,
                    swapChain.getImageCount(),
                    dispExtent.width, dispExtent.height,
                    renRes.width, renRes.height);
                break;
            }
            case render::upscaling::FrameGenAction::SwitchOff:
                upscaleManager->applyFrameGenSettings(postprocess::FrameGenSettings{}, 0, 0, 0, 0, 0);
                break;
            case render::upscaling::FrameGenAction::Keep:
                break;
            }

            // Reflex. DLSS Frame Generation REQUIRES Reflex, so it is forced On while Frame Gen is
            // active even if the user left Reflex off. Otherwise the user's standalone Reflex setting
            // applies. applyReflexSettings is a no-op when unsupported. VK-1810: the warning below is
            // written once per episode, not on every full apply.
            const bool frameGenBlockedByReflex = settings.frameGen.enabled && dlssSRActive
                                                 && !upscaleManager->isFrameGenActive()
                                                 && !upscaleManager->isReflexSupported();
            if (frameGenBlockedByReflex && !frameGenReflexWarningLogged)
            {
                vfLogWarning("Frame Generation requested but Reflex is unavailable on this "
                             "adapter; Frame Generation will not be enabled.");
            }
            frameGenReflexWarningLogged = frameGenBlockedByReflex;
            upscaleManager->applyReflexSettings(
                render::upscaling::effectiveReflexFor(settings.reflex, upscaleManager->isFrameGenActive()));
        }

        // VK-1655: jitter follows the upscaler that actually runs (DLSS needs temporal jitter) rather than the
        // requested setting, and is set after the block above so the viewport extent is the render extent it
        // just applied.
        if (cameraController)
        {
            cameraController->setTAAEnabled(upscaleManager && upscaleManager->isActive());
            const auto renderExtent = swapChain.getSwapchainExtent();
            const auto displayExtent = swapChain.getDisplayExtent();
            cameraController->setJitterExtents(renderExtent.width, renderExtent.height,
                                               displayExtent.width, displayExtent.height);
        }

        // SSR
        if (settings.ssr.enabled)
        {
            renderHandler->applySSRSettings(settings.ssr);
        }
        else
        {
            renderHandler->resetSSR();
        }
    }

    void OffScreenController::applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state)
    {
        // VK-1804: the Weather service calls this on every frame while weather is enabled, so it stays
        // narrow. It must NOT go through applyPostProcessSettings: that also re-applies the upscaler,
        // frame generation, Reflex, the jitter extents and SSR, none of which weather changes, and the
        // Reflex part was a Streamline call plus an INFO log line on every call.
        //
        // The state is compared with the LIVE settings, not with the previous weather write: when an
        // editor window applies a stale copy of the settings and so overwrites the rain droplets or the
        // fog, the next weather frame sees the difference and writes them again.
        const bool changed = postprocess::applyWeatherState(currentPostProcessSettings, state);
        if (!changed && weatherPostProcessDelivered) return;

        // Same retry contract as applyPostProcessSettings: render() retries until the fog lands.
        hasPendingVolumetricFog = !applyVolumetricFogInternal(currentPostProcessSettings.volumetricFog);

        auto* renderHandler = offScreen->getRenderPassHandler();
        auto* pipeline = renderHandler ? renderHandler->getPostProcessPipeline() : nullptr;
        if (pipeline)
            pipeline->applySettings(currentPostProcessSettings);

        // Without a pipeline nothing was delivered, so the next weather frame tries again even when
        // the values are unchanged.
        weatherPostProcessDelivered = (pipeline != nullptr);
    }

    void OffScreenController::retryPendingVolumetricFog()
    {
        if (!hasPendingVolumetricFog) return;
        if (applyVolumetricFogInternal(currentPostProcessSettings.volumetricFog))
            hasPendingVolumetricFog = false;
    }

    bool OffScreenController::applyVolumetricFogInternal(const postprocess::VolumetricFogSettings& fog)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return false;

        auto* gpuRenderer = renderHandler->getGPUDrivenRenderer();
        if (!gpuRenderer || !renderHandler->isGPUDrivenRendererInitialized()) return false;

        if (fog.enabled && !gpuRenderer->getVolumetricPipeline())
        {
            gpuRenderer->initVolumetricFog(fog.quality);
            activeVolumetricQuality = fog.quality;
        }
        else if (fog.enabled && gpuRenderer->getVolumetricPipeline()
                 && fog.quality != activeVolumetricQuality)
        {
            device.getLogicalDevice().waitIdle();
            renderHandler->resetVolumetricFogComposite();
            gpuRenderer->initVolumetricFog(fog.quality);
            activeVolumetricQuality = fog.quality;
        }

        if (gpuRenderer->getVolumetricPipeline())
        {
            gpuRenderer->updateVolumetricSettings(fog);
            gpuRenderer->setVolumetricFogEnabled(fog.enabled);

            if (!renderHandler->getVolumetricFogComposite())
                renderHandler->initVolumetricFogComposite(gpuRenderer->getVolumetricPipeline());

            auto* composite = renderHandler->getVolumetricFogComposite();
            if (composite)
                composite->setIntensity(fog.intensity);
        }

        // Past the gate a fog init failure is permanent (renderer init is one-shot); retrying would only spam its warning.
        return true;
    }

    postprocess::PostProcessSettings OffScreenController::getPostProcessSettings() const
    {
        return currentPostProcessSettings;
    }

    void OffScreenController::setPostProcessEnabled(bool enabled)
    {
        currentPostProcessSettings.enabled = enabled;

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* pipeline = renderHandler->getPostProcessPipeline();
        if (pipeline)
            pipeline->applySettings(currentPostProcessSettings);
    }

    bool OffScreenController::isPostProcessEnabled() const
    {
        return currentPostProcessSettings.enabled;
    }

    void OffScreenController::setViewMode(uint32_t mode)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (renderHandler) renderHandler->setViewMode(mode);
    }

    uint32_t OffScreenController::getViewMode() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        return renderHandler ? renderHandler->getViewMode() : 0;
    }

    void OffScreenController::setFrustumCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setFrustumCullingEnabled(enabled);
    }

    void OffScreenController::setLODSelectionEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setLODSelectionEnabled(enabled);
    }

    void OffScreenController::setLODCrossfadeEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setLODCrossfadeEnabled(enabled);
    }

    void OffScreenController::setMeshletFrustumCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setMeshletFrustumCullingEnabled(enabled);
    }

    void OffScreenController::setMeshletBackfaceCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setMeshletBackfaceCullingEnabled(enabled);
    }

    void OffScreenController::setMeshletOcclusionCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setMeshletOcclusionCullingEnabled(enabled);
    }

    void OffScreenController::setDistanceCullingEnabled(bool enabled)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpuDriven = renderHandler->getGPUDrivenRenderer();
        if (gpuDriven) gpuDriven->setDistanceCullingEnabled(enabled);

        renderHandler->setVFXDistanceCullingEnabled(enabled);
        renderHandler->setBillboardDistanceCullingEnabled(enabled);
        renderHandler->setTerrainDistanceCullingEnabled(enabled);
    }

    void OffScreenController::setCategoryDistance(uint32_t category, float distance)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpuDriven = renderHandler->getGPUDrivenRenderer();
        if (gpuDriven) gpuDriven->setCategoryDistance(category, distance);

        if (category == render::gpudriven::ObjectCategory::Terrain)
            renderHandler->setTerrainDrawDistance(distance);
        else if (category == render::gpudriven::ObjectCategory::VFX)
            renderHandler->setVFXDrawDistance(distance);
        else if (category == render::gpudriven::ObjectCategory::Billboard)
            renderHandler->setBillboardDrawDistance(distance);
    }

    void OffScreenController::setShadowDistanceMultiplier(float multiplier)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (!rh) return;
        auto* gpuDriven = rh->getGPUDrivenRenderer();
        if (gpuDriven) gpuDriven->setShadowDistanceMultiplier(multiplier);
    }

    void OffScreenController::setGlobalLodBias(float bias)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setGlobalLodBias(bias);
    }

    void OffScreenController::setFoliageDensityScale(float scale) // VK-1582
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setFoliageDensityScale(scale);
    }

    void OffScreenController::setTerrainFrustumCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainFrustumCullingEnabled(enabled);
    }

    void OffScreenController::setTerrainMeshletCullingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainMeshletCullingEnabled(enabled);
    }

    void OffScreenController::setWBOITEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setWBOITEnabled(enabled);
    }

    void OffScreenController::setTerrainRenderingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainRenderingEnabled(enabled);
    }

    void OffScreenController::setBillboardRenderingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setBillboardRenderingEnabled(enabled);
    }

    services::BillboardRenderStats OffScreenController::getBillboardStats() const
    {
        services::BillboardRenderStats stats;
        stats.renderingEnabled = false;

        auto* rh = offScreen->getRenderPassHandler();
        auto* gpuDriven = rh ? rh->getGPUDrivenRenderer() : nullptr;
        if (!gpuDriven || !gpuDriven->isBillboardRenderingEnabled()) return stats;

        const auto& gpuStats = gpuDriven->getBillboardStats();
        stats.renderingEnabled = true;
        stats.totalInstances = gpuStats.totalInstances;
        stats.visibleInstances = gpuStats.visibleInstances;
        stats.culledByFrustum = gpuStats.culledByFrustum;
        stats.culledByDistance = gpuStats.culledByDistance;
        return stats;
    }

    void OffScreenController::setDecalRenderingEnabled(bool enabled)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setDecalRenderingEnabled(enabled);
    }

    void OffScreenController::setDecalDrawList(const std::vector<services::DecalRenderData>& decals)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setDecalDrawList(decals);
    }

    void OffScreenController::setTerrainLODBias(float bias)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainLODBias(bias);
    }

    void OffScreenController::setTerrainErrorThreshold(float threshold)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainErrorThreshold(threshold);
    }

    void OffScreenController::setTerrainTextureScale(float scale)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainTextureScale(scale);
    }

    void OffScreenController::setVFXRuntimeProvider(services::IVFXRuntimeProvider* provider)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setVFXRuntimeProvider(provider);
    }

    void OffScreenController::setTerrainRenderProvider(services::ITerrainRenderProvider* provider)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setTerrainRenderProvider(provider);
    }

    void OffScreenController::setOceanRenderProvider(services::IOceanRenderProvider* provider)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setOceanRenderProvider(provider);
    }

    void OffScreenController::setGrassRenderProvider(services::IGrassRenderProvider* provider)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setGrassRenderProvider(provider);
    }

    void OffScreenController::setVegetationRenderProvider(services::IVegetationRenderProvider* provider)
    {
        auto* rh = offScreen->getRenderPassHandler();
        if (rh) rh->setVegetationRenderProvider(provider);
    }

    render::RenderPassHandler* OffScreenController::getRenderPassHandler() const
    {
        return offScreen ? offScreen->getRenderPassHandler() : nullptr;
    }

    plugin::RenderHookHandle OffScreenController::registerRenderHook(
        plugin::RenderPassHookPoint hookPoint,
        plugin::RenderHookCallback callback)
    {
        auto* handler = offScreen ? offScreen->getRenderPassHandler() : nullptr;
        if (!handler) return {};
        return handler->registerRenderHook(hookPoint, std::move(callback));
    }

    void OffScreenController::unregisterRenderHook(plugin::RenderHookHandle handle)
    {
        auto* handler = offScreen ? offScreen->getRenderPassHandler() : nullptr;
        if (handler)
            handler->unregisterRenderHook(handle);
    }

    void OffScreenController::addTerrainFrustum(const glm::mat4& viewProjection, const glm::vec3& cameraPos)
    {
        auto* handler = offScreen ? offScreen->getRenderPassHandler() : nullptr;
        if (handler)
        {
            math::Frustum frustum;
            frustum.extractFromMatrix(viewProjection);
            handler->addTerrainFrustum(frustum, cameraPos);
        }
    }

    void OffScreenController::clearAdditionalTerrainFrustums()
    {
        auto* handler = offScreen ? offScreen->getRenderPassHandler() : nullptr;
        if (handler)
            handler->clearAdditionalTerrainFrustums();
    }

}
