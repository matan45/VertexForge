#pragma once

#include "EventDispatcher.hpp"

#include <functional>
#include <utility>
#include <vector>

namespace events
{
    // A subscriber may be a script, and a script may destroy any entity, the sender included. So code that walks a view
    // or a map, or that holds a component, adds its notifications here and publishes them when it is done with both.
    class PendingNotifications
    {
    private:
        std::vector<std::function<void()>> pending;

    public:
        template<typename Notification>
        void add(Notification notification)
        {
            pending.push_back([notification = std::move(notification)]
            {
                EventDispatcher::instance().publish(notification);
            });
        }

        void publishAll()
        {
            for (const auto& publish : std::exchange(pending, {}))
            {
                publish();
            }
        }
    };
}
