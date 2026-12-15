#include "AnimatorSystemController.hpp"
#include "../animation/RuntimeAnimatorSystem.hpp"
#include "../../services/events/animation/AnimationEventEvents.hpp"
#include "../../services/data/EntityConversion.hpp"
#include <utility>
#include <vector>

// VK-1829: its own translation unit, so Tests.exe links the drain without the rest of the controller.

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
}
