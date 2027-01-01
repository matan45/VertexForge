#include "OffScreenAdapter.hpp"
#include "../../controllers/OffScreen.hpp"
#include "../../services/data/EntityConversion.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/asset/AssetDatabaseEvents.hpp"
#include "../../services/events/lifecycle/AssetLifecycleEvents.hpp"
#include "resource/AssetTypes.hpp"
#include "print/Log.hpp"

namespace core {

    OffScreenAdapter::OffScreenAdapter(controllers::OffScreen* offScreen)
        : offScreen(offScreen)
    {
        auto& dispatcher = events::EventDispatcher::instance();
        assetReleaseToken = dispatcher.subscribe<events::lifecycle::AssetReleaseReadyNotification>(
            [this](const events::lifecycle::AssetReleaseReadyNotification& notification)
            {
                if (!this->offScreen) return;

                switch (notification.type)
                {
                case resource::AssetType::Mesh:
                    this->offScreen->meshRelease(notification.path);
                    vfLogInfo("OffScreenAdapter: Released mesh GPU resources for '{}'", notification.path);
                    break;
                case resource::AssetType::Texture:
                case resource::AssetType::HDR:
                    this->offScreen->textureRelease(notification.path);
                    vfLogInfo("OffScreenAdapter: Released texture GPU resources for '{}'", notification.path);
                    break;
                case resource::AssetType::Material:
                    this->offScreen->materialRelease(notification.path);
                    vfLogInfo("OffScreenAdapter: Released material GPU resources for '{}'", notification.path);
                    break;
                default:
                    break;
                }
            });

        // VK-1867, VK-1900: published in the AssetLifecycle stage, with the render thread idle.
        assetReloadToken = dispatcher.subscribe<events::lifecycle::AssetReloadedNotification>(
            [this](const events::lifecycle::AssetReloadedNotification& notification)
            {
                if (!this->offScreen) return;

                switch (notification.type)
                {
                case resource::AssetType::Mesh:
                    this->offScreen->meshReload(notification.path);
                    vfLogInfo("OffScreenAdapter: Reloaded mesh GPU resources for '{}'", notification.path);
                    break;
                case resource::AssetType::Texture:
                    this->offScreen->textureReload(notification.path);
                    break;
                case resource::AssetType::HDR:
                    this->offScreen->hdrReload(notification.path);
                    break;
                default:
                    break;
                }
            });

        pathsChangedToken = dispatcher.subscribe<events::assetdb::AssetPathsChangedNotification>(
            [this](const events::assetdb::AssetPathsChangedNotification& notification)
            {
                if (this->offScreen) this->offScreen->assetsMoved(notification.assets);
            });
    }

    OffScreenAdapter::~OffScreenAdapter()
    {
        if (pathsChangedToken.isValid())
        {
            events::EventDispatcher::instance().unsubscribe(pathsChangedToken);
        }
        if (assetReleaseToken.isValid())
        {
            events::EventDispatcher::instance().unsubscribe(assetReleaseToken);
        }
        if (assetReloadToken.isValid())
        {
            events::EventDispatcher::instance().unsubscribe(assetReloadToken);
        }
    }

    void* OffScreenAdapter::render() {
        return offScreen ? offScreen->render() : nullptr;
    }

    void* OffScreenAdapter::render(const std::function<void()>& preRenderCallback) {
        return offScreen ? offScreen->render(preRenderCallback) : nullptr;
    }

    void* OffScreenAdapter::getRenderedTexture() const {
        return offScreen ? offScreen->getRenderedTexture() : nullptr;
    }

    uint64_t OffScreenAdapter::requestViewportReadback(uint32_t settleFrames) {
        return offScreen ? offScreen->requestViewportReadback(settleFrames) : 0;
    }

    services::ViewportReadbackResult OffScreenAdapter::takeViewportReadback(uint64_t ticket) {
        if (!offScreen) {
            services::ViewportReadbackResult result;
            result.state = services::ViewportReadbackResult::State::Failed;
            return result;
        }
        return offScreen->takeViewportReadback(ticket);
    }

    void OffScreenAdapter::iblSet(std::string_view iblPath) {
        if (offScreen) {
            offScreen->iblSet(iblPath);
        }
    }

    void OffScreenAdapter::iblSetCameraMatrices(const glm::mat4& view, const glm::mat4& projection) {
        if (offScreen) {
            offScreen->iblSetCameraMatrices(view, projection);
        }
    }

    void OffScreenAdapter::iblSetParams(float intensity, float rotationDeg, const glm::vec3& tint) {
        if (offScreen) {
            offScreen->iblSetParams(intensity, rotationDeg, tint);
        }
    }

    void OffScreenAdapter::iblRemove() {
        if (offScreen) {
            offScreen->iblRemove();
        }
    }

    std::string OffScreenAdapter::meshLoad(std::string_view meshPath) {
        return offScreen ? offScreen->meshLoad(meshPath) : "";
    }

    void OffScreenAdapter::meshUnload(const std::string& meshId) {
        if (offScreen) {
            offScreen->meshUnload(meshId);
        }
    }

    void OffScreenAdapter::meshUpdateCamera(services::CameraId cameraId, const glm::mat4& view,
                                             const glm::mat4& projection, const glm::vec3& cameraPos, float time) {
        if (offScreen) {
            offScreen->meshUpdateCamera(cameraId, view, projection, cameraPos, time);
        }
    }

    bool OffScreenAdapter::isMeshLoaded(const std::string& meshPath) const {
        return offScreen && offScreen->isMeshLoaded(meshPath);
    }

    std::vector<std::string> OffScreenAdapter::getLoadedMeshes() const {
        return offScreen ? offScreen->getLoadedMeshes() : std::vector<std::string>{};
    }

    std::optional<services::MeshBounds> OffScreenAdapter::getMeshBoundingBox(const std::string& meshPath) const {
        return offScreen ? offScreen->getMeshBoundingBox(meshPath) : std::nullopt;
    }

    void OffScreenAdapter::prepareCameras() {
        if (offScreen) {
            offScreen->prepareCameras();
        }
    }

    void OffScreenAdapter::prepareFrameCameraFrustums() {
        if (offScreen) {
            offScreen->prepareFrameCameraFrustums();
        }
    }

    void OffScreenAdapter::prepareFrameAudioSpheres() {
        if (offScreen) {
            offScreen->prepareFrameAudioSpheres();
        }
    }

    void OffScreenAdapter::prepareFrameLightGizmos() {
        if (offScreen) {
            offScreen->prepareFrameLightGizmos();
        }
    }

    void OffScreenAdapter::setFontFallbackChain(std::span<const std::string> fontPaths) {
        if (offScreen) {
            offScreen->setFontFallbackChain(fontPaths);
        }
    }

    void OffScreenAdapter::invalidateFont(const std::string& fontPath) {
        if (offScreen) {
            offScreen->invalidateFont(fontPath);
        }
    }

    void OffScreenAdapter::prepareSceneData() {
        if (offScreen) {
            offScreen->prepareSceneData();
        }
    }

    void OffScreenAdapter::setShowBillboardIcons(bool show) {
        if (offScreen) {
            offScreen->setShowBillboardIcons(show);
        }
    }

    bool OffScreenAdapter::getShowBillboardIcons() const {
        return offScreen && offScreen->getShowBillboardIcons();
    }

    bool OffScreenAdapter::loadBillboardAtlas(const std::string& atlasPath) {
        return offScreen && offScreen->loadBillboardAtlas(atlasPath);
    }

    void OffScreenAdapter::removeCamera(services::CameraId id) {
        if (offScreen) {
            offScreen->removeCamera(id);
        }
    }

    services::CullingDebugStats OffScreenAdapter::getCullingStats() const {
        return offScreen ? offScreen->getCullingStats() : services::CullingDebugStats{};
    }

    services::TerrainDrawHealth OffScreenAdapter::getTerrainDrawHealth() const {
        return offScreen ? offScreen->getTerrainDrawHealth() : services::TerrainDrawHealth{};
    }

    void OffScreenAdapter::applyShadowSettings(const types::RenderSettings& settings) {
        if (offScreen) {
            offScreen->applyShadowSettings(settings);
        }
    }

    services::ShadowStats OffScreenAdapter::getShadowStats() const {
        return offScreen ? offScreen->getShadowStats() : services::ShadowStats{};
    }

    types::RTShadowStats OffScreenAdapter::getRTShadowStats() const {
        return offScreen ? offScreen->getRTShadowStats() : types::RTShadowStats{};
    }

    services::GPUPipelineStatus OffScreenAdapter::getGPUPipelineStatus() const {
        return offScreen ? offScreen->getGPUPipelineStatus() : services::GPUPipelineStatus{};
    }

    void OffScreenAdapter::setPlayMode(bool playMode) {
        if (offScreen) {
            offScreen->setPlayMode(playMode);
        }
    }

    void OffScreenAdapter::waitForIdle() {
        if (offScreen) {
            offScreen->waitForIdle();
        }
    }

    void OffScreenAdapter::setShowDebugRendering(bool show) {
        if (offScreen) {
            offScreen->setShowDebugRendering(show);
        }
    }

    bool OffScreenAdapter::getShowDebugRendering() const {
        return offScreen ? offScreen->getShowDebugRendering() : true;
    }

    void OffScreenAdapter::setShowGrid(bool show) {
        if (offScreen) {
            offScreen->setShowGrid(show);
        }
    }

    bool OffScreenAdapter::getShowGrid() const {
        return offScreen ? offScreen->getShowGrid() : true;
    }

    void OffScreenAdapter::prepareGrid() {
        if (offScreen) {
            offScreen->prepareGrid();
        }
    }

    void OffScreenAdapter::setShowPhysicsDebug(bool show) {
        if (offScreen) {
            offScreen->setShowPhysicsDebug(show);
        }
    }

    bool OffScreenAdapter::getShowPhysicsDebug() const {
        return offScreen ? offScreen->getShowPhysicsDebug() : false;
    }

    void OffScreenAdapter::prepareFramePhysicsColliders() {
        if (offScreen) {
            offScreen->prepareFramePhysicsColliders();
        }
    }

    void OffScreenAdapter::prepareFrameSelectionOutline(
        const std::vector<services::EntityHandle>& selectedEntities) {
        if (!offScreen) {
            return;
        }
        // Graphics speaks raw entt ids, not service handles. Dead handles need
        // no filtering here: EntityStateService normalizes on write, and an id
        // that no longer matches any MeshRenderData simply resolves to no slot.
        std::vector<uint32_t> entityIds;
        entityIds.reserve(selectedEntities.size());
        for (const auto& handle : selectedEntities) {
            if (!handle.isValid()) continue;
            entityIds.push_back(static_cast<uint32_t>(services::internal::fromHandle(handle)));
        }
        offScreen->setSelectedEntities(std::move(entityIds));
    }

    void OffScreenAdapter::setViewMode(uint32_t mode) {
        if (offScreen) {
            offScreen->setViewMode(mode);
        }
    }

    uint32_t OffScreenAdapter::getViewMode() const {
        return offScreen ? offScreen->getViewMode() : 0;
    }

    void OffScreenAdapter::setShowClusterDebug(bool show) {
        if (offScreen) {
            offScreen->setShowClusterDebug(show);
        }
    }

    bool OffScreenAdapter::getShowClusterDebug() const {
        return offScreen ? offScreen->getShowClusterDebug() : false;
    }

    void OffScreenAdapter::prepareFrameClusterDebug() {
        if (offScreen) {
            offScreen->prepareFrameClusterDebug();
        }
    }

    void OffScreenAdapter::setShowShadowDebug(bool show) {
        if (offScreen) {
            offScreen->setShowShadowDebug(show);
        }
    }

    bool OffScreenAdapter::getShowShadowDebug() const {
        return offScreen ? offScreen->getShowShadowDebug() : false;
    }

    void OffScreenAdapter::prepareFrameShadowDebug() {
        if (offScreen) {
            offScreen->prepareFrameShadowDebug();
        }
    }

    void OffScreenAdapter::setShowWireframe(bool show) {
        if (offScreen) {
            offScreen->setShowWireframe(show);
        }
    }

    bool OffScreenAdapter::getShowWireframe() const {
        return offScreen ? offScreen->getShowWireframe() : false;
    }

    void OffScreenAdapter::setShowNavmeshDebug(bool show) {
        if (offScreen) {
            offScreen->setShowNavmeshDebug(show);
        }
    }

    bool OffScreenAdapter::getShowNavmeshDebug() const {
        return offScreen ? offScreen->getShowNavmeshDebug() : false;
    }

    void OffScreenAdapter::setWorldMaskDebugEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setWorldMaskDebugEnabled(enabled);
        }
    }

    bool OffScreenAdapter::getWorldMaskDebugEnabled() const {
        return offScreen ? offScreen->getWorldMaskDebugEnabled() : true;
    }

    void OffScreenAdapter::updateNavmeshDebugMesh(const std::vector<glm::vec3>& vertices,
                                                   const std::vector<uint32_t>& indices) {
        if (offScreen) {
            offScreen->updateNavmeshDebugMesh(vertices, indices);
        }
    }

    void OffScreenAdapter::clearNavmeshDebugMesh() {
        if (offScreen) {
            offScreen->clearNavmeshDebugMesh();
        }
    }

    void OffScreenAdapter::prepareFrameUICanvasOutlines() {
        if (offScreen) {
            offScreen->prepareFrameUICanvasOutlines();
        }
    }

    void OffScreenAdapter::prepareFrameUIImages() {
        if (offScreen) {
            offScreen->prepareFrameUIImages();
        }
    }

    void OffScreenAdapter::setFrustumCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setFrustumCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setOcclusionCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setOcclusionCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setLODSelectionEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setLODSelectionEnabled(enabled);
        }
    }

    void OffScreenAdapter::setLODCrossfadeEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setLODCrossfadeEnabled(enabled);
        }
    }

    void OffScreenAdapter::setMeshletFrustumCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setMeshletFrustumCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setMeshletBackfaceCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setMeshletBackfaceCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setMeshletOcclusionCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setMeshletOcclusionCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setDistanceCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setDistanceCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setCategoryDistance(uint32_t category, float distance) {
        if (offScreen) {
            offScreen->setCategoryDistance(category, distance);
        }
    }

    void OffScreenAdapter::setShadowDistanceMultiplier(float multiplier) {
        if (offScreen) {
            offScreen->setShadowDistanceMultiplier(multiplier);
        }
    }

    void OffScreenAdapter::setGlobalLodBias(float bias) {
        if (offScreen) {
            offScreen->setGlobalLodBias(bias);
        }
    }

    void OffScreenAdapter::setFoliageDensityScale(float scale) { // VK-1582
        if (offScreen) {
            offScreen->setFoliageDensityScale(scale);
        }
    }

    void OffScreenAdapter::setTerrainFrustumCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setTerrainFrustumCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setTerrainMeshletCullingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setTerrainMeshletCullingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setWBOITEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setWBOITEnabled(enabled);
        }
    }

    void OffScreenAdapter::setTerrainRenderingEnabled(bool enabled) {
        if (offScreen) {
            offScreen->setTerrainRenderingEnabled(enabled);
        }
    }

    void OffScreenAdapter::setTerrainLODBias(float bias) {
        if (offScreen) {
            offScreen->setTerrainLODBias(bias);
        }
    }

    void OffScreenAdapter::setTerrainErrorThreshold(float threshold) {
        if (offScreen) {
            offScreen->setTerrainErrorThreshold(threshold);
        }
    }

    void OffScreenAdapter::setTerrainTextureScale(float scale) {
        if (offScreen) {
            offScreen->setTerrainTextureScale(scale);
        }
    }

    void OffScreenAdapter::setUIViewportOffset(const glm::vec2& offset, const glm::vec2& panelSize) {
        if (offScreen) {
            offScreen->setUIViewportOffset(offset, panelSize);
        }
    }

    void OffScreenAdapter::applyAtmosphereSettings(const render::atmosphere::AtmosphereSettings& settings) {
        if (offScreen) {
            offScreen->applyAtmosphereSettings(settings);
        }
    }

    render::atmosphere::AtmosphereSettings OffScreenAdapter::getAtmosphereSettings() const {
        return offScreen ? offScreen->getAtmosphereSettings() : render::atmosphere::AtmosphereSettings{};
    }

    void OffScreenAdapter::applyCloudSettings(const render::cloud::CloudSettings& settings) {
        if (offScreen) {
            offScreen->applyCloudSettings(settings);
        }
    }

    render::cloud::CloudSettings OffScreenAdapter::getCloudSettings() const {
        return offScreen ? offScreen->getCloudSettings() : render::cloud::CloudSettings{};
    }

    void OffScreenAdapter::setSnowAccumulation(float value) {
        if (offScreen) {
            offScreen->setSnowAccumulation(value);
        }
    }

    void OffScreenAdapter::setWetness(float value) {
        if (offScreen) {
            offScreen->setWetness(value);
        }
    }

    void OffScreenAdapter::setVFXRuntimeProvider(services::IVFXRuntimeProvider* provider) {
        if (offScreen) {
            offScreen->setVFXRuntimeProvider(provider);
        }
    }

    void OffScreenAdapter::setTerrainRenderProvider(services::ITerrainRenderProvider* provider) {
        if (offScreen) {
            offScreen->setTerrainRenderProvider(provider);
        }
    }

    void OffScreenAdapter::setOceanRenderProvider(services::IOceanRenderProvider* provider) {
        if (offScreen) {
            offScreen->setOceanRenderProvider(provider);
        }
    }

    void OffScreenAdapter::setGrassRenderProvider(services::IGrassRenderProvider* provider) {
        if (offScreen) {
            offScreen->setGrassRenderProvider(provider);
        }
    }

    void OffScreenAdapter::setVegetationRenderProvider(services::IVegetationRenderProvider* provider) {
        if (offScreen) {
            offScreen->setVegetationRenderProvider(provider);
        }
    }

}
