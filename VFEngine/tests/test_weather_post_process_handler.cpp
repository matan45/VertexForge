#include <doctest.h>

#include "events/EventDispatcher.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "impl/render/WeatherPostProcessHandler.hpp"
#include "providers/render/IPostProcessProvider.hpp"

#include <vector>

// VK-1804: the ApplyWeatherPostProcessCommand handler that EditorRenderServiceImpl and
// RuntimeRenderServiceImpl both register through registerWeatherPostProcessHandler. It must hand
// every weather write to the provider's narrow entry point (never the full apply, which re-runs the
// upscaler, frame generation and Reflex) and tolerate a missing provider.

namespace
{
    // Records what the handler forwards to the renderer.
    class RecordingPostProcessProvider : public services::IPostProcessProvider
    {
    public:
        std::vector<postprocess::WeatherPostProcessState> weatherWrites;
        int fullApplies = 0;

        void applyPostProcessSettings(const postprocess::PostProcessSettings&) override { ++fullApplies; }
        postprocess::PostProcessSettings getPostProcessSettings() const override { return {}; }
        void setPostProcessEnabled(bool) override {}
        bool isPostProcessEnabled() const override { return false; }
        services::UpscaleStatus getUpscaleStatus() const override { return {}; }
        void applyWeatherPostProcess(const postprocess::WeatherPostProcessState& state) override
        {
            weatherWrites.push_back(state);
        }
    };

    // The render services never unregister this handler, so each test case removes it itself when
    // it ends (also when a REQUIRE aborts it) and later test cases start clean.
    struct WeatherHandlerCleanup
    {
        ~WeatherHandlerCleanup()
        {
            events::EventDispatcher::instance()
                .unregisterCommandHandler<events::postprocess::ApplyWeatherPostProcessCommand>();
        }
    };
}

TEST_SUITE("WeatherPostProcessHandler")
{
    TEST_CASE("the handler forwards every weather write to the provider's narrow entry point")
    {
        WeatherHandlerCleanup cleanup;
        auto& dispatcher = events::EventDispatcher::instance();

        RecordingPostProcessProvider provider;
        services::registerWeatherPostProcessHandler(dispatcher, &provider);

        events::postprocess::ApplyWeatherPostProcessCommand command;
        command.state.fogUniformDensity = 0.31f;
        command.state.fogHeightDensity = 0.32f;
        command.state.fogColor = {0.41f, 0.42f, 0.43f};
        command.state.rainDropletsEnabled = true;
        command.state.rainDropletsIntensity = 0.51f;
        dispatcher.execute(command);

        REQUIRE(provider.weatherWrites.size() == 1);
        CHECK((provider.weatherWrites.front() == command.state));
        CHECK(provider.fullApplies == 0);

        // The handler keeps no state of its own: an identical write is forwarded again. Whether it
        // changes anything is decided by the renderer, against its live settings.
        dispatcher.execute(command);
        CHECK(provider.weatherWrites.size() == 2);
        CHECK(provider.fullApplies == 0);
    }

    TEST_CASE("a null provider is tolerated")
    {
        WeatherHandlerCleanup cleanup;
        auto& dispatcher = events::EventDispatcher::instance();

        services::registerWeatherPostProcessHandler(dispatcher, nullptr);

        events::postprocess::ApplyWeatherPostProcessCommand command;
        command.state.rainDropletsEnabled = true;
        CHECK_NOTHROW(dispatcher.execute(command));
    }
}
