// mType headers must come first to avoid Windows macro conflicts
#include <services/ScriptInterpreter.hpp>

#include "ScriptAnimationEventBridge.hpp"
#include "../../services/events/animation/AnimationEventEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"

#include "print/Log.hpp"
namespace core
{
    ScriptAnimationEventBridge::ScriptAnimationEventBridge(
        ::services::ScriptInterpreter* interpreter,
        const std::unordered_map<uint64_t, std::unordered_set<std::string>>& instanceToInterfaces,
        std::unordered_map<uint64_t, std::any>& instanceToObject,
        const std::unordered_map<uint64_t, ::services::EntityHandle>& instanceToEntity)
        : interpreter(interpreter)
        , listeners("ScriptAnimationEventBridge", instanceToInterfaces, instanceToObject, instanceToEntity)
    {
    }

    void ScriptAnimationEventBridge::subscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        tokens.push_back(dispatcher.subscribe<::events::animation::AnimationEventFiredNotification>(
            [this](const ::events::animation::AnimationEventFiredNotification& notif)
            {
                dispatchAnimationEvent(notif.entity, notif.eventName, notif.stateName, notif.payload);
            }));

        vfLogInfo("[ScriptAnimationEventBridge] Subscribed to animation events");
    }

    void ScriptAnimationEventBridge::unsubscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        for (auto& token : tokens)
        {
            if (token.isValid()) dispatcher.unsubscribe(token);
        }
        tokens.clear();

        vfLogInfo("[ScriptAnimationEventBridge] Unsubscribed from animation events");
    }

    void ScriptAnimationEventBridge::dispatchAnimationEvent(
        ::services::EntityHandle entity,
        const std::string& eventName,
        const std::string& stateName,
        const std::string& payload)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        if (!registry.valid(static_cast<entt::entity>(entity.id))) return;

        auto* scriptComp = registry.try_get<components::ScriptComponent>(
            static_cast<entt::entity>(entity.id));
        if (!scriptComp) return;

        listeners.callEach(*interpreter, listeners.onEntity(entity, kAnimationEventListener), "onAnimationEvent",
                           std::vector{value::Value(eventName), value::Value(stateName), value::Value(payload)});
    }
}
