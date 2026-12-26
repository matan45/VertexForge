#pragma once
#include "../../services/providers/render/IPostProcessProvider.hpp"

namespace controllers
{
    class OffScreen;
}

namespace core
{
    class PostProcessAdapter : public services::IPostProcessProvider
    {
    private:
        controllers::OffScreen* offScreen;
        bool handlersRegistered = false;

    public:
        explicit PostProcessAdapter(controllers::OffScreen* offScreen);
        ~PostProcessAdapter() override;

        PostProcessAdapter(const PostProcessAdapter&) = delete;
        PostProcessAdapter& operator=(const PostProcessAdapter&) = delete;

        // VK-1821: registers the GetUpscaleSupportQuery handler. Editor only; the Runtime never calls it.
        void init();
        void cleanUp(); // unregisters it

        void applyPostProcessSettings(const postprocess::PostProcessSettings& settings) override;
        postprocess::PostProcessSettings getPostProcessSettings() const override;
        void setPostProcessEnabled(bool enabled) override;
        bool isPostProcessEnabled() const override;
        services::UpscaleStatus getUpscaleStatus() const override;
        void applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state) override;
    };
}
