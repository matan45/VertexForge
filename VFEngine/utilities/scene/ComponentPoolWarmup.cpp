#include "ComponentPoolWarmup.hpp"
#include "../components/Components.hpp"
#include "../threading/ParallelView.hpp"

namespace scene
{
    namespace
    {
        template<typename... Components>
        void warmPools(entt::registry& registry, entt::type_list<Components...>)
        {
            threading::assureStorages<Components...>(registry);
        }

        template<typename... Types>
        void warmContext(entt::registry& registry, entt::type_list<Types...>)
        {
            // emplace keeps an existing value.
            (registry.ctx().emplace<Types>(), ...);
        }
    }

    void warmComponentPools(entt::registry& registry)
    {
        warmPools(registry, components::AllEngineComponents{});
        warmContext(registry, components::WarmedContextTypes{});
    }
}
