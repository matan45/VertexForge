// mType headers must come first to avoid Windows macro conflicts
#include <services/ScriptInterpreter.hpp>
#include <value/ValueShim.hpp>

#include "ScriptDestructionEventBridge.hpp"
#include "../api/NativeHelpers.hpp"
#include "events/EventDispatcher.hpp"
#include "events/destruction/DestructionEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"

#include "print/Log.hpp"

namespace core
{
    ScriptDestructionEventBridge::ScriptDestructionEventBridge(
        ::services::ScriptInterpreter* interpreter,
        const std::unordered_map<uint64_t, std::unordered_set<std::string>>& instanceToInterfaces,
        std::unordered_map<uint64_t, std::any>& instanceToObject,
        const std::unordered_map<uint64_t, ::services::EntityHandle>& instanceToEntity)
        : interpreter(interpreter)
        , listeners("ScriptDestructionEventBridge", instanceToInterfaces, instanceToObject, instanceToEntity)
    {
    }

    void ScriptDestructionEventBridge::subscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        tokens.push_back(dispatcher.subscribe<::events::destruction::DamageAppliedNotification>(
            [this](const ::events::destruction::DamageAppliedNotification& notif)
            {
                std::vector<value::Value> args;
                args.push_back(value::Value(static_cast<double>(notif.damageAmount)));
                args.push_back(value::Value(static_cast<double>(notif.remainingHealth)));
                args.push_back(api::makeVec3Array(notif.impactPoint));
                args.push_back(api::makeVec3Array(notif.impactDirection));
                args.push_back(value::Value(static_cast<int64_t>(notif.damageType)));

                listeners.callEach(*interpreter, listeners.onEntity(notif.entity, kDestructionListener),
                                   "onDamageReceived", args);
            }));

        tokens.push_back(dispatcher.subscribe<::events::destruction::DestructionTriggeredNotification>(
            [this](const ::events::destruction::DestructionTriggeredNotification& notif)
            {
                std::vector<value::Value> args;
                args.push_back(api::makeVec3Array(notif.impactPoint));
                args.push_back(api::makeVec3Array(notif.impactDirection));

                listeners.callEach(*interpreter, listeners.onEntity(notif.entity, kDestructionListener),
                                   "onDestroyed", args);
            }));

        tokens.push_back(dispatcher.subscribe<::events::destruction::FragmentDetachedNotification>(
            [this](const ::events::destruction::FragmentDetachedNotification& notif)
            {
                std::vector<value::Value> args;
                args.push_back(value::Value(static_cast<int64_t>(notif.fragmentEntity.id)));
                args.push_back(value::Value(static_cast<int64_t>(notif.fragmentIndex)));

                listeners.callEach(*interpreter, listeners.onEntity(notif.sourceEntity, kDestructionListener),
                                   "onFragmentCollision", args);
            }));

        vfLogInfo("[ScriptDestructionEventBridge] Subscribed to destruction events");
    }

    void ScriptDestructionEventBridge::unsubscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        for (auto& token : tokens)
        {
            dispatcher.unsubscribe(token);
        }
        tokens.clear();
    }
}
