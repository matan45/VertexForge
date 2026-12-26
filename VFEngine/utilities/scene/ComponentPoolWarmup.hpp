#pragma once
#include <entt/entt.hpp>

namespace scene
{
    // VK-1825: creates every engine component pool (components::AllEngineComponents) and the registry context variables
    // the render thread creates on first use (components::WarmedContextTypes). EnTT creates a pool on the first
    // non-const view/get/storage/emplace of a type, which inserts into the registry's pool map; two threads doing that
    // at once corrupt the map (the VK-1820 crash). Call it on the main thread right after EntityRegistry::init(), before
    // any frame task or the render thread touches the registry. Creating a pool that already exists does nothing.
    void warmComponentPools(entt::registry& registry);
}
