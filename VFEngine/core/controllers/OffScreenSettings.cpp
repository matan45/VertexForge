#include "OffScreen.hpp"
#include "OffScreenController.hpp"

namespace controllers {

	void OffScreen::applyPostProcessSettings(const postprocess::PostProcessSettings& settings)
	{
		offScreenController->applyPostProcessSettings(settings);
	}

	void OffScreen::applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state)
	{
		offScreenController->applyWeatherPostProcess(state);
	}

	postprocess::PostProcessSettings OffScreen::getPostProcessSettings() const
	{
		return offScreenController->getPostProcessSettings();
	}

	void OffScreen::setPostProcessEnabled(bool enabled)
	{
		offScreenController->setPostProcessEnabled(enabled);
	}

	bool OffScreen::isPostProcessEnabled() const
	{
		return offScreenController->isPostProcessEnabled();
	}

	void OffScreen::setVFXRuntimeProvider(services::IVFXRuntimeProvider* provider)
	{
		offScreenController->setVFXRuntimeProvider(provider);
	}

	void OffScreen::setTerrainRenderProvider(services::ITerrainRenderProvider* provider)
	{
		offScreenController->setTerrainRenderProvider(provider);
	}

	void OffScreen::setOceanRenderProvider(services::IOceanRenderProvider* provider)
	{
		offScreenController->setOceanRenderProvider(provider);
	}

	void OffScreen::setGrassRenderProvider(services::IGrassRenderProvider* provider)
	{
		offScreenController->setGrassRenderProvider(provider);
	}

	void OffScreen::setVegetationRenderProvider(services::IVegetationRenderProvider* provider)
	{
		offScreenController->setVegetationRenderProvider(provider);
	}

	void OffScreen::setRaycastCursorUV(const glm::vec2& uv)
	{
		offScreenController->setRaycastCursorUV(uv);
	}

	void OffScreen::clearRaycastCursor()
	{
		offScreenController->clearRaycastCursor();
	}

	terrain::TerrainHitResult OffScreen::getTerrainHitResult() const
	{
		return offScreenController->getTerrainHitResult();
	}

	void OffScreen::setBrushOverlayParams(float radius, float falloff, float shape, float stampRotation)
	{
		offScreenController->setBrushOverlayParams(radius, falloff, shape, stampRotation);
	}

	bool OffScreen::applyBrushGPU(
		std::vector<float>& heightData,
		const terrain::BrushGPUParams& params)
	{
		return offScreenController->applyBrushGPU(heightData, params);
	}

	bool OffScreen::applyHydraulicErosionGPU(
		std::vector<float>& field,
		const std::vector<uint32_t>& validMask,
		const terrain::HydraulicGPUParams& params)
	{
		return offScreenController->applyHydraulicErosionGPU(field, validMask, params);
	}

	void OffScreen::setStampData(
		const std::vector<float>& heights,
		uint32_t width, uint32_t height)
	{
		offScreenController->setStampData(heights, width, height);
	}

	void OffScreen::clearStampData()
	{
		offScreenController->clearStampData();
	}

	render::RenderPassHandler* OffScreen::getRenderPassHandler() const
	{
		return offScreenController ? offScreenController->getRenderPassHandler() : nullptr;
	}

	plugin::RenderHookHandle OffScreen::registerRenderHook(
		plugin::RenderPassHookPoint hookPoint,
		plugin::RenderHookCallback callback)
	{
		if (!offScreenController) return {};
		return offScreenController->registerRenderHook(hookPoint, std::move(callback));
	}

	void OffScreen::unregisterRenderHook(plugin::RenderHookHandle handle)
	{
		if (offScreenController)
			offScreenController->unregisterRenderHook(handle);
	}

	void OffScreen::addOtherView(const glm::mat4& view, const glm::mat4& projection, const glm::vec3& position,
	                             uint32_t heightPixels, uint32_t cullingMask)
	{
		if (offScreenController)
			offScreenController->addOtherView(view, projection, position, heightPixels, cullingMask);
	}

	void OffScreen::clearOtherViews()
	{
		if (offScreenController)
			offScreenController->clearOtherViews();
	}

	void OffScreen::applyAtmosphereSettings(const render::atmosphere::AtmosphereSettings& settings)
	{
		offScreenController->applyAtmosphereSettings(settings);
	}

	render::atmosphere::AtmosphereSettings OffScreen::getAtmosphereSettings() const
	{
		return offScreenController->getAtmosphereSettings();
	}

	void OffScreen::applyCloudSettings(const render::cloud::CloudSettings& settings)
	{
		offScreenController->applyCloudSettings(settings);
	}

	render::cloud::CloudSettings OffScreen::getCloudSettings() const
	{
		return offScreenController->getCloudSettings();
	}

	void OffScreen::setSnowAccumulation(float value)
	{
		offScreenController->setSnowAccumulation(value);
	}

	void OffScreen::setWetness(float value)
	{
		offScreenController->setWetness(value);
	}

	void OffScreen::applyGISettings(const render::gi::GISettings& settings)
	{
		offScreenController->applyGISettings(settings);
	}

	render::gi::GISettings OffScreen::getGISettings() const
	{
		return offScreenController->getGISettings();
	}

	render::gi::GIDebugStats OffScreen::getGIDebugStats() const
	{
		return offScreenController->getGIDebugStats();
	}

	bool OffScreen::registerHLODMesh(const render::mesh::InMemoryMeshData& mesh)
	{
		return offScreenController->registerHLODMesh(mesh);
	}

	void OffScreen::releaseHLODMesh(const std::string& meshKey)
	{
		offScreenController->releaseHLODMesh(meshKey);
	}

}
