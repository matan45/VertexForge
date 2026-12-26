#include "AnimatorSystemController.hpp"
#include "../animation/RuntimeAnimatorSystem.hpp"
#include "../../services/events/animation/AnimationEventEvents.hpp"
#include "../../services/events/animation/AnimationSnapshotEvents.hpp"
#include "../../services/data/EntityConversion.hpp"
#include "scene/EntityRegistry.hpp"
#include <utility>
#include <vector>

// VK-1829, VK-1836: its own translation unit, so Tests.exe links the event drain and the snapshot
// handlers without the rest of the controller.

namespace controllers
{
    void AnimatorSystemController::publishFiredAnimationEvents()
    {
        // Animation.dll links its own Services copy, so it only queues fired events. Scripts
        // (IAnimationEventListener, Animator::pollEvent) and VFX combo triggers listen here.
        std::vector<animation::FiredAnimationEvent> fired =
            animation::RuntimeAnimatorSystem::instance().takeFiredAnimationEvents();
        if (fired.empty())
            return;

        auto& dispatcher = events::EventDispatcher::instance();
        for (auto& event : fired)
        {
            events::animation::AnimationEventFiredNotification notification;
            notification.entity = services::internal::toHandle(event.entity);
            notification.eventName = std::move(event.eventName);
            notification.stateName = std::move(event.stateName);
            notification.payload = std::move(event.payload);
            dispatcher.publish(notification);
        }
    }

    void AnimatorSystemController::registerSnapshotHandlers()
    {
        // Registered on the EXE's dispatcher: Animation.dll's copy, where RuntimeAnimatorSystem used to
        // register them, never sees WorldSectorServiceImpl's events, so every World-mode sector unload
        // threw "No handler registered". Both events come from the main thread with the render thread
        // idle: the WorldSector stage, or the Edit->Play sector reset.
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerQueryHandler<events::animation::snapshot::CaptureAnimationSnapshotQuery>(
            [](const events::animation::snapshot::CaptureAnimationSnapshotQuery& query)
            {
                return animation::RuntimeAnimatorSystem::instance().captureSnapshot(
                    services::internal::fromHandle(query.entity));
            });
        dispatcher.registerCommandHandler<events::animation::snapshot::RestoreAnimationSnapshotCommand>(
            [](const events::animation::snapshot::RestoreAnimationSnapshotCommand& command)
            {
                const entt::entity entity = services::internal::fromHandle(command.entity);
                if (scene::EntityRegistry::getRegistry().valid(entity))
                    animation::RuntimeAnimatorSystem::instance().queueSnapshotRestore(entity, command.snapshot);
            });
    }

    void AnimatorSystemController::unregisterSnapshotHandlers()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.unregisterQueryHandler<events::animation::snapshot::CaptureAnimationSnapshotQuery>();
        dispatcher.unregisterCommandHandler<events::animation::snapshot::RestoreAnimationSnapshotCommand>();
    }
}
