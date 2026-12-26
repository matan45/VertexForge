#include "ComponentPoolAudit.hpp"

#if defined(DEBUG) || defined(VF_DEVELOPMENT)
#include "EntityRegistry.hpp"
#include "../print/Log.hpp"
#endif

namespace scene
{
    void ComponentPoolAudit::arm(const entt::registry& registry)
    {
        for (const auto& pool : registry.storage())
        {
            known.insert(pool.first);
        }
        armed = true;
    }

    std::vector<std::string> ComponentPoolAudit::collectNew(const entt::registry& registry)
    {
        std::vector<std::string> created;
        for (const auto& pool : registry.storage())
        {
            if (known.insert(pool.first).second)
            {
                created.emplace_back(pool.second.info().name());
            }
        }
        return created;
    }

    namespace poolAudit
    {
#if defined(DEBUG) || defined(VF_DEVELOPMENT)
        namespace
        {
            ComponentPoolAudit& processAudit()
            {
                static ComponentPoolAudit audit;
                return audit;
            }
        }

        void armBeforeFrameTasks()
        {
            processAudit().arm(EntityRegistry::getRegistry());
        }

        void reportPoolsCreatedSinceArm()
        {
            ComponentPoolAudit& audit = processAudit();
            if (!audit.isArmed())
            {
                return;
            }
            for (const std::string& name : audit.collectNew(EntityRegistry::getRegistry()))
            {
                vfLogError("[ECS] VK-1825: the EnTT pool '{}' was created while frame tasks or the render thread were "
                           "running, which can corrupt the registry's pool map. Create it at startup: add the type to "
                           "components::AllEngineComponents, or call registry.storage<T>() in the plugin's onInitialize.",
                           name);
            }
        }
#else
        void armBeforeFrameTasks()
        {
        }

        void reportPoolsCreatedSinceArm()
        {
        }
#endif
    }
}
