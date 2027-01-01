#pragma once

#include "NativeAPIRegistry.hpp"
#include "../../services/data/EntityHandle.hpp"
#include "print/Log.hpp"

#include <any>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace core
{
    struct ScriptListener
    {
        uint64_t instanceId;
        ::services::EntityHandle entity;
        const char* interfaceName;
    };

    // How every event bridge reaches the scripts. A callback may destroy entities, its own included, and detach or load
    // scripts, and each of that changes these maps of ScriptingAdapter. So the listeners are listed first, and call()
    // looks each of them up again.
    class ScriptListeners
    {
    private:
        const char* bridgeName;
        const std::unordered_map<uint64_t, std::unordered_set<std::string>>& instanceToInterfaces;
        const std::unordered_map<uint64_t, std::any>& instanceToObject;
        const std::unordered_map<uint64_t, ::services::EntityHandle>& instanceToEntity;

    public:
        ScriptListeners(const char* bridgeName,
                        const std::unordered_map<uint64_t, std::unordered_set<std::string>>& instanceToInterfaces,
                        const std::unordered_map<uint64_t, std::any>& instanceToObject,
                        const std::unordered_map<uint64_t, ::services::EntityHandle>& instanceToEntity)
            : bridgeName(bridgeName)
            , instanceToInterfaces(instanceToInterfaces)
            , instanceToObject(instanceToObject)
            , instanceToEntity(instanceToEntity)
        {
        }

        std::vector<ScriptListener> onEntity(::services::EntityHandle entity, const char* interfaceName) const
        {
            const std::string name(interfaceName);
            std::vector<ScriptListener> listeners;
            for (const auto& [instanceId, owner] : instanceToEntity)
            {
                if (owner == entity && implements(instanceId, name))
                    listeners.push_back({instanceId, owner, interfaceName});
            }
            return listeners;
        }

        std::vector<ScriptListener> everywhere(const char* interfaceName) const
        {
            const std::string name(interfaceName);
            std::vector<ScriptListener> listeners;
            for (const auto& [instanceId, owner] : instanceToEntity)
            {
                if (implements(instanceId, name)) listeners.push_back({instanceId, owner, interfaceName});
            }
            return listeners;
        }

        // Nothing when the listener is gone meanwhile, or when its callback failed (logged here).
        template<typename Interpreter, typename Value>
        std::optional<Value> call(Interpreter& interpreter, const ScriptListener& listener, const char* methodName,
                                  const std::vector<Value>& args) const
        {
            const auto entity = instanceToEntity.find(listener.instanceId);
            const auto object = instanceToObject.find(listener.instanceId);
            if (entity == instanceToEntity.end() || entity->second != listener.entity ||
                object == instanceToObject.end() || !implements(listener.instanceId, listener.interfaceName))
                return std::nullopt;

            try
            {
                const Value script = std::any_cast<const Value&>(object->second); // a copy: the call may erase it
                AmbientScriptContext context(listener.entity, listener.instanceId);
                return interpreter.callMethod(script, methodName, args);
            }
            catch (const std::exception& e)
            {
                vfLogWarning("[{}] {} callback error: {}", bridgeName, methodName, e.what());
                return std::nullopt;
            }
        }

        template<typename Interpreter, typename Value>
        void callEach(Interpreter& interpreter, const std::vector<ScriptListener>& listeners, const char* methodName,
                      const std::vector<Value>& args) const
        {
            for (const ScriptListener& listener : listeners)
            {
                call(interpreter, listener, methodName, args);
            }
        }

    private:
        bool implements(uint64_t instanceId, const std::string& interfaceName) const
        {
            const auto interfaces = instanceToInterfaces.find(instanceId);
            return interfaces != instanceToInterfaces.end() && interfaces->second.contains(interfaceName);
        }
    };
}
