// mType headers must come first to avoid Windows macro conflicts
#include <services/ScriptInterpreter.hpp>

#include "ScriptOceanEventBridge.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"

#include "print/Log.hpp"

namespace core
{
    ScriptOceanEventBridge::ScriptOceanEventBridge(
        ::services::ScriptInterpreter* interpreter,
        const std::unordered_map<uint64_t, std::unordered_set<std::string>>& instanceToInterfaces,
        std::unordered_map<uint64_t, std::any>& instanceToObject,
        const std::unordered_map<uint64_t, ::services::EntityHandle>& instanceToEntity)
        : interpreter(interpreter)
        , listeners("ScriptOceanEventBridge", instanceToInterfaces, instanceToObject, instanceToEntity)
    {
    }

    void ScriptOceanEventBridge::subscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        tokens.push_back(dispatcher.subscribe<::events::ocean::ObjectEnteredWaterNotification>(
            [this](const ::events::ocean::ObjectEnteredWaterNotification& notif)
            {
                dispatchWaterEnter(notif.entity, notif.position, notif.verticalSpeed);
            }));

        tokens.push_back(dispatcher.subscribe<::events::ocean::ObjectExitedWaterNotification>(
            [this](const ::events::ocean::ObjectExitedWaterNotification& notif)
            {
                dispatchWaterExit(notif.entity);
            }));

        vfLogInfo("[ScriptOceanEventBridge] Subscribed to water enter/exit events");
    }

    void ScriptOceanEventBridge::unsubscribeAll()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        for (auto& token : tokens)
        {
            if (token.isValid()) dispatcher.unsubscribe(token);
        }
        tokens.clear();

        vfLogInfo("[ScriptOceanEventBridge] Unsubscribed from water enter/exit events");
    }

    void ScriptOceanEventBridge::dispatchWaterEnter(::services::EntityHandle entity,
                                                    const glm::vec3& position,
                                                    float verticalSpeed)
    {
        const std::vector ownArgs{value::Value(verticalSpeed)};
        const std::vector args{value::Value(static_cast<int>(entity.id)), value::Value(position.x),
                               value::Value(position.y), value::Value(position.z), value::Value(verticalSpeed)};
        for (const ScriptListener& listener : listeners.everywhere(kWaterListener))
        {
            if (listener.entity == entity)
                listeners.call(*interpreter, listener, "onWaterEnter", ownArgs);
            listeners.call(*interpreter, listener, "onEntityWaterEnter", args);
        }
    }

    void ScriptOceanEventBridge::dispatchWaterExit(::services::EntityHandle entity)
    {
        const std::vector args{value::Value(static_cast<int>(entity.id))};
        for (const ScriptListener& listener : listeners.everywhere(kWaterListener))
        {
            if (listener.entity == entity)
                listeners.call(*interpreter, listener, "onWaterExit", std::vector<value::Value>{});
            listeners.call(*interpreter, listener, "onEntityWaterExit", args);
        }
    }
}
