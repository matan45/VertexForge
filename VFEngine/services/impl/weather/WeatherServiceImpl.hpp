#pragma once

#include "../../interfaces/weather/IWeatherService.hpp"
#include "PrecipitationController.hpp"
#include "weather/WeatherStateMachine.hpp"
#include "weather/WeatherSchedule.hpp"
#include "weather/LightningGenerator.hpp"
#include "weather/WeatherZoneEvaluator.hpp"
#include "weather/WeatherAudioController.hpp"
#include "../../events/EventTypes.hpp"
#include <memory>
#include <mutex>

namespace services
{
    class IVFXRuntimeProvider;
    class RainController;
    class SnowController;

    class WeatherServiceImpl : public IWeatherService
    {
    public:
        explicit WeatherServiceImpl(IVFXRuntimeProvider* vfxProvider = nullptr);
        ~WeatherServiceImpl() override;

        void registerEventHandlers() override;

    private:
        void onUpdate(float deltaTime);

        void registerWeatherCommands();
        void registerWeatherQueries();

        glm::vec3 queryCameraPosition();
        weather::WeatherState evaluateZones(const weather::WeatherState& globalWeather);
        void publishZoneTransitions();

        void applyCloudWeather(const weather::WeatherState& ws);
        void applyAtmosphereWeather(const weather::WeatherState& ws);
        // VK-1804: the fog density and colour plus the rain droplets, in ONE narrow command
        // (ApplyWeatherPostProcessCommand). Never a full post-process apply: weather runs every frame.
        void applyPostProcessWeather(const weather::WeatherState& ws);
        void applyWindWeather(const weather::WeatherState& ws);

        void updateAccumulation(float deltaTime, const weather::WeatherState& state);
        void updateLightning(float deltaTime, const weather::WeatherState& state);
        void cleanupEffects();

        weather::WeatherStateMachine stateMachine;
        weather::WeatherSchedule schedule;
        bool weatherEnabled = false;
        bool scheduleEnabled = false;
        float snowAccumulation = 0.0f;
        float wetness = 0.0f;

        glm::vec3 baseSunIrradiance{0.0f};
        float baseAerialIntensity = 0.0f;
        float baseAmbientIntensity = 0.0f; // VK-1569: base for dynamic-ambient weather multiplier
        bool basesAtmosCaptured = false;
        // What applyAtmosphereWeather last wrote into ambientIntensity. If the live value differs on
        // the next tick, some other writer (the Atmosphere slider, a script native, a scene load)
        // moved it, and that value becomes the new base — otherwise weather would pin the field to a
        // snapshot taken once and the user could never tune ambient while weather runs.
        // NOTE: baseSunIrradiance/baseAerialIntensity have the same one-shot-snapshot behavior.
        float lastWrittenAmbient = -1.0f; // <0 = nothing written yet

        IVFXRuntimeProvider* vfxProvider = nullptr;
        std::unique_ptr<PrecipitationController> rainController;
        std::unique_ptr<PrecipitationController> snowController;
        weather::LightningGenerator lightningGenerator;
        weather::WeatherZoneEvaluator zoneEvaluator;
        weather::WeatherAudioController audioController;
        glm::vec3 cachedCameraPos{0.0f};

        // VK-1724: where the viewport renders from (the editor camera in Edit mode), from the
        // CameraPositionUpdatedNotification it publishes every frame on the main thread. Weather
        // follows it when the scene has no CameraComponent. The Weather frame task runs on a
        // worker, hence the mutex.
        std::mutex viewportCameraMutex;
        glm::vec3 viewportCameraPos{0.0f};
        bool hasViewportCameraPos = false;
        ::events::SubscriptionToken cameraPositionToken;
    };
}
