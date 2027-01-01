#include "PostProcessAdapter.hpp"
#include "../../controllers/OffScreen.hpp"
#include "../../graphics/core/VulkanContext.hpp"
#include "../../graphics/render/upscaling/UpscaleManager.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/render/UpscaleSupportEvents.hpp"

namespace core
{
    PostProcessAdapter::PostProcessAdapter(controllers::OffScreen* offScreen)
        : offScreen(offScreen)
    {
    }

    PostProcessAdapter::~PostProcessAdapter()
    {
        cleanUp();
    }

    void PostProcessAdapter::init()
    {
        if (handlersRegistered)
            return;
        handlersRegistered = true;

        events::EventDispatcher::instance().registerQueryHandler<events::postprocess::GetUpscaleSupportQuery>(
            [](const events::postprocess::GetUpscaleSupportQuery&) -> postprocess::UpscaleSupport
            {
                // No instance: Streamline did not start, which is what a default UpscaleSupport says.
                const auto* manager = render::upscaling::UpscaleManager::getInstance();
                return manager ? manager->getFeatureSupport() : postprocess::UpscaleSupport{};
            });
        events::EventDispatcher::instance().registerQueryHandler<events::postprocess::GetUpscaleResultsQuery>(
            [](const events::postprocess::GetUpscaleResultsQuery&) -> postprocess::UpscaleResults
            {
                const auto* manager = render::upscaling::UpscaleManager::getInstance();
                return manager ? manager->getLastResults() : postprocess::UpscaleResults{};
            });
    }

    void PostProcessAdapter::cleanUp()
    {
        if (!handlersRegistered)
            return;
        handlersRegistered = false;

        events::EventDispatcher::instance().unregisterQueryHandler<events::postprocess::GetUpscaleSupportQuery>();
        events::EventDispatcher::instance().unregisterQueryHandler<events::postprocess::GetUpscaleResultsQuery>();
    }

    void PostProcessAdapter::applyPostProcessSettings(const postprocess::PostProcessSettings& settings)
    {
        if (offScreen)
        {
            offScreen->applyPostProcessSettings(settings);
        }
    }

    postprocess::PostProcessSettings PostProcessAdapter::getPostProcessSettings() const
    {
        return offScreen ? offScreen->getPostProcessSettings() : postprocess::PostProcessSettings{};
    }

    void PostProcessAdapter::setPostProcessEnabled(bool enabled)
    {
        if (offScreen)
        {
            offScreen->setPostProcessEnabled(enabled);
        }
    }

    bool PostProcessAdapter::isPostProcessEnabled() const
    {
        return offScreen && offScreen->isPostProcessEnabled();
    }

    services::UpscaleStatus PostProcessAdapter::getUpscaleStatus() const
    {
        services::UpscaleStatus status{};
        status.streamlineAvailable = render::upscaling::UpscaleManager::isStreamlineAvailable();
        status.dlssSupported = render::upscaling::UpscaleManager::isDLSSAvailable();

        // VK-1821: the sizes OffScreenViewPort creates its targets with, so they are right in every mode and also
        // without Streamline. The ResolutionManager exists only with Streamline.
        const auto& swapChain = *VulkanContext::getSwapChain();
        const vk::Extent2D renderExtent = swapChain.getSwapchainExtent();
        const vk::Extent2D displayExtent = swapChain.getDisplayExtent();
        status.renderWidth = renderExtent.width;
        status.renderHeight = renderExtent.height;
        status.displayWidth = displayExtent.width;
        status.displayHeight = displayExtent.height;

        auto* mgr = render::upscaling::UpscaleManager::getInstance();
        if (mgr)
        {
            status.activeMode = mgr->getActiveMode();
            status.dlssGSupported = mgr->isDLSSGSupported();
            status.frameGenActive = mgr->isFrameGenActive();
            status.dlssRRSupported = mgr->isDLSSRRSupported();
            status.dlssRRActive = mgr->isDLSSRRActive();
            status.dlssRRFallback = mgr->isDLSSRREvalFailed();

            status.reflexSupported = mgr->isReflexSupported();
            status.reflexActive = mgr->isReflexActive();
            status.reflexMode = mgr->getActiveReflexMode();

            // getUpscaleStatus runs on the ImGui/main thread, so the non-thread-safe
            // slReflexGetState inside getLatency() is safe here.
            auto latency = mgr->getLatency();
            status.latencyValid = latency.valid;
            status.gpuFrameTimeUs = latency.gpuFrameTimeUs;
            status.totalLatencyUs = latency.totalLatencyUs;
        }
        return status;
    }

    void PostProcessAdapter::applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state)
    {
        if (offScreen)
        {
            offScreen->applyWeatherPostProcess(state);
        }
    }
}
