#include "OffScreenController.hpp"
#include "../render/OffScreenViewPort.hpp"
#include "../render/RenderPassHandler.hpp"
#include "../render/gpudriven/GPUDrivenRenderer.hpp"
#include "../render/mesh/MeshStreamManager.hpp"
#include "../render/gi/RadianceCascadeManager.hpp"
#include "../render/gi/SSGIPipeline.hpp"
#include "../render/gi/GIDebugRenderer.hpp"
#include "../render/shadow/ShadowSystem.hpp"
#include "../../services/events/render/LightStreamingEvents.hpp"

namespace controllers
{
    void OffScreenController::applyAtmosphereSettings(const render::atmosphere::AtmosphereSettings& settings)
    {
        currentAtmosphereSettings = settings;

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        renderHandler->applyAtmosphereSettings(settings);
    }

    render::atmosphere::AtmosphereSettings OffScreenController::getAtmosphereSettings() const
    {
        return currentAtmosphereSettings;
    }

    void OffScreenController::applyCloudSettings(const render::cloud::CloudSettings& settings)
    {
        currentCloudSettings = settings;

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        renderHandler->applyCloudSettings(settings);
    }

    render::cloud::CloudSettings OffScreenController::getCloudSettings() const
    {
        return currentCloudSettings;
    }

    void OffScreenController::setSnowAccumulation(float value)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        renderHandler->setSnowAccumulation(value);
    }

    void OffScreenController::setWetness(float value)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        renderHandler->setWetness(value);
    }

    void OffScreenController::applyGISettings(const render::gi::GISettings& settings)
    {
        pendingGISettings = settings;
        hasPendingGISettings = !applyGISettingsInternal(settings);
    }

    void OffScreenController::retryPendingGISettings()
    {
        if (!hasPendingGISettings) return;
        if (applyGISettingsInternal(pendingGISettings))
            hasPendingGISettings = false;
    }

    bool OffScreenController::applyGISettingsInternal(const render::gi::GISettings& settings)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        // The GPU-driven renderer initializes lazily on the first prepared frame, after scene load;
        // initGI needs its light layout, color formats and mesh pipelines, so wait for it.
        if (!renderHandler || !renderHandler->isGPUDrivenRendererInitialized()) return false;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu)
            gpu->applyGISettings(settings);

        if (settings.enabled && settings.ssgiEnabled)
        {
            renderHandler->initSSGI();
            if (auto* ssgi = renderHandler->getSSGIPipeline())
                ssgi->updateSettings(settings);
        }
        else
        {
            renderHandler->resetSSGI();
        }
        return true;
    }

    render::gi::GISettings OffScreenController::getGISettings() const
    {
        // Report the requested settings while they wait for the renderer.
        if (hasPendingGISettings) return pendingGISettings;

        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return {};

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu)
            return gpu->getGISettings();
        return {};
    }

    render::gi::GIDebugStats OffScreenController::getGIDebugStats() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return {};

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getGICascadeManager())
            return gpu->getGICascadeManager()->getDebugStats();
        return {};
    }

    void OffScreenController::setLightStreamingConfig(const render::lighting::LightStreamingConfig& config)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getLightStreamManager())
            gpu->getLightStreamManager()->setConfig(config);
    }

    render::lighting::LightStreamingConfig OffScreenController::getLightStreamingConfig() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return {};

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getLightStreamManager())
            return gpu->getLightStreamManager()->getConfig();
        return {};
    }

    render::lighting::LightStreamingStats OffScreenController::getLightStreamingStats() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return {};

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getLightStreamManager())
            return gpu->getLightStreamManager()->getStats();
        return {};
    }

    events::render::lightstreaming::ShadowStreamingStats OffScreenController::getShadowStreamingStats() const
    {
        events::render::lightstreaming::ShadowStreamingStats stats;

        auto* renderHandler = offScreen->getRenderPassHandler();
        auto* gpu = renderHandler ? renderHandler->getGPUDrivenRenderer() : nullptr;
        const auto* shadowSystem = gpu ? gpu->getShadowSystem() : nullptr;
        if (!shadowSystem) return stats;

        stats.poolUtilization = shadowSystem->getPoolUtilization();
        // beginFrame returns before it resets the counters while shadows are off, so they would be stale.
        if (shadowSystem->isShadowsEnabled())
        {
            const auto pages = shadowSystem->getPageStreamingStats();
            stats.pagesAllocatedThisFrame = pages.allocated;
            stats.pagesEvictedThisFrame = pages.evicted;
            stats.pendingPages = pages.pending;
        }
        return stats;
    }

    bool OffScreenController::isLightStreamingRunning() const
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        auto* gpu = renderHandler ? renderHandler->getGPUDrivenRenderer() : nullptr;
        return gpu && gpu->getLightStreamManager();
    }

    void OffScreenController::registerSectorLights(uint64_t sectorId, const std::vector<uint32_t>& lightEntityIds)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getLightStreamManager())
        {
            gpu->getLightStreamManager()->registerSectorLights(sectorId, lightEntityIds);

            // Pre-warm shadow maps for shadow-casting lights in the loaded sector
            if (gpu->getLightBufferManager())
                gpu->getLightBufferManager()->preWarmShadowsForLights(lightEntityIds);
        }
    }

    void OffScreenController::unregisterSectorLights(uint64_t sectorId)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (gpu && gpu->getLightStreamManager())
            gpu->getLightStreamManager()->unregisterSectorLights(sectorId);
    }

    bool OffScreenController::registerHLODMesh(const render::mesh::InMemoryMeshData& meshData)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return false;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (!gpu) return false;

        auto* streamManager = gpu->getMeshStreamManager();
        if (!streamManager) return false;

        return streamManager->registerInMemoryMesh(meshData);
    }

    void OffScreenController::releaseHLODMesh(const std::string& meshKey)
    {
        auto* renderHandler = offScreen->getRenderPassHandler();
        if (!renderHandler) return;

        auto* gpu = renderHandler->getGPUDrivenRenderer();
        if (!gpu) return;

        if (auto* streamManager = gpu->getMeshStreamManager())
            streamManager->releaseInMemoryMesh(meshKey);
    }
}
