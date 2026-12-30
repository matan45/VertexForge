#pragma once
#include "../components/Components.hpp"

#include <entt/entt.hpp>

namespace scene
{
    // A prefab or a UI layer that is open in an editor window: in the registry, but not in the game. Only its root has
    // the tag.
    inline bool isInEditorSandbox(const entt::registry& registry, entt::entity entity)
    {
        while (registry.valid(entity))
        {
            if (registry.any_of<components::PreviewSandboxTagComponent, components::UIPreviewTagComponent>(entity))
                return true;
            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            entity = parent ? parent->parent : entt::entity{entt::null};
        }
        return false;
    }
}
