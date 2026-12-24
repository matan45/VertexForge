#pragma once
#include <entt/entt.hpp>
#include "../../services/data/AnimatorDebugTypes.hpp"
#include "../../services/data/AnimationAuthoringData.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include <optional>
#include <string>
#include <cstdint>
#include <vector>

namespace controllers
{
    class AnimatorSystemController
    {
    public:
        void init();
        void cleanUp();

        void setFloat(entt::entity entity, const std::string& paramName, float value);
        void setInt(entt::entity entity, const std::string& paramName, int32_t value);
        void setBool(entt::entity entity, const std::string& paramName, bool value);
        void setTrigger(entt::entity entity, const std::string& paramName);

        [[nodiscard]] float getFloat(entt::entity entity, const std::string& paramName) const;
        [[nodiscard]] int32_t getInt(entt::entity entity, const std::string& paramName) const;
        [[nodiscard]] bool getBool(entt::entity entity, const std::string& paramName) const;

        void play(entt::entity entity);
        void pause(entt::entity entity);
        void stop(entt::entity entity);
        void reset(entt::entity entity);

        [[nodiscard]] bool isPlaying(entt::entity entity) const;
        [[nodiscard]] bool isBlending(entt::entity entity) const;
        [[nodiscard]] std::string getCurrentState(entt::entity entity) const;
        [[nodiscard]] float getNormalizedTime(entt::entity entity) const;
        [[nodiscard]] services::AnimatorPlaybackInfo getPlayback(entt::entity entity) const;
        [[nodiscard]] bool hasAnimator(entt::entity entity) const;

        bool forceTransitionTo(entt::entity entity, const std::string& stateName, float blendDuration);

        void setRootMotion(entt::entity entity, bool enabled);
        [[nodiscard]] bool getRootMotion(entt::entity entity) const;

        // Debug
        [[nodiscard]] services::AnimatorRuntimeDebugData getDebugData(entt::entity entity, uint32_t layerIndex) const;

        // Layer management
        void setLayerWeight(entt::entity entity, uint32_t layerIndex, float weight);
        [[nodiscard]] float getLayerWeight(entt::entity entity, uint32_t layerIndex) const;
        [[nodiscard]] uint32_t getLayerCount(entt::entity entity) const;
        [[nodiscard]] std::string getLayerName(entt::entity entity, uint32_t layerIndex) const;

        // Edit-mode preview (VK-1656): main thread, edit mode only (callers refuse Play).
        services::AnimationEditPreviewResult startEditPreview(entt::entity entity,
                                                              const services::AnimationEditPreviewRequest& request);
        bool stopEditPreview(entt::entity entity);
        bool stopAllEditPreviews();
        [[nodiscard]] std::optional<services::AnimationEditPreviewStatus> getEditPreviewStatus(entt::entity entity) const;

        // VK-1829: publishes the animation events Animation.dll queued this frame as
        // AnimationEventFiredNotification on this binary's EventDispatcher. Main thread, once per frame
        // after the animation update (prepareMeshes). Static: the outbox belongs to the process-wide
        // RuntimeAnimatorSystem, and more than one controller exists. In AnimatorSystemControllerEvents.cpp.
        static void publishFiredAnimationEvents();

        // VK-1836: answer CaptureAnimationSnapshotQuery / RestoreAnimationSnapshotCommand on this
        // binary's EventDispatcher (WorldSectorServiceImpl sends them for streamed sector entities)
        // through the process-wide RuntimeAnimatorSystem. Called by init() / cleanUp(); static for the
        // same reason as above. In AnimatorSystemControllerEvents.cpp.
        static void registerSnapshotHandlers();
        static void unregisterSnapshotHandlers();

    private:
        // Animation.dll links its own Services copy, so its EventDispatcher never receives the
        // EXE's notifications: init() forwards them into RuntimeAnimatorSystem's request queue.
        std::vector<events::ScopedSubscription> forwarders;
    };
}
