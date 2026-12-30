#pragma once
#include "Entity.hpp"
#include "../components/Components.hpp"
#include <entt/entt.hpp>

namespace scene
{
    // Gives every visible play-once billboard that has no start the current shader time. Call it on the main thread,
    // before the billboards are gathered. editorOnly is how a marker is hidden, so a hidden one starts when it is shown.
    inline void startBillboardAnimations(entt::registry& registry, float shaderTime)
    {
        for (auto [entity, billboard] : registry.view<components::BillboardComponent>().each())
        {
            if (billboard.animStartTime || billboard.loopAnimation || billboard.editorOnly) continue;
            if (!Entity::isEffectivelyActive(registry, entity)) continue;
            billboard.animStartTime = shaderTime;
        }
    }

    inline void resetBillboardAnimations(entt::registry& registry)
    {
        for (auto [entity, billboard] : registry.view<components::BillboardComponent>().each())
        {
            billboard.animStartTime.reset();
        }
    }
}
