#pragma once
#include "../components/Components.hpp"

#include <entt/entt.hpp>

namespace scene
{
    // A prefab or a UI layer that is open in an editor window: in the registry, but not in the game. Only its root has
    // the tag. Returns that root, entt::null for an entity of the scene.
    inline entt::entity editorSandboxRoot(const entt::registry& registry, entt::entity entity)
    {
        while (registry.valid(entity))
        {
            if (registry.any_of<components::PreviewSandboxTagComponent, components::UIPreviewTagComponent>(entity))
                return entity;
            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            entity = parent ? parent->parent : entt::entity{entt::null};
        }
        return entt::null;
    }

    // For a pass that runs once when Play starts, and for lookups.
    inline bool isInEditorSandbox(const entt::registry& registry, entt::entity entity)
    {
        return editorSandboxRoot(registry, entity) != entt::null;
    }

    // For a loop that acts on the world: the entity and all its parents are active, and it is not in an open prefab or
    // UI layer.
    inline bool isActiveInScene(const entt::registry& registry, entt::entity entity)
    {
        if (!registry.valid(entity))
            return false;
        while (registry.valid(entity))
        {
            if (registry.any_of<components::PreviewSandboxTagComponent, components::UIPreviewTagComponent>(entity))
                return false;
            const auto* name = registry.try_get<components::NameComponent>(entity);
            if (name && !name->isActive)
                return false;
            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            entity = parent ? parent->parent : entt::entity{entt::null};
        }
        return true;
    }

    // Both are entities of the scene, or both belong to the same open prefab or UI layer.
    inline bool inSameSpace(const entt::registry& registry, entt::entity a, entt::entity b)
    {
        return editorSandboxRoot(registry, a) == editorSandboxRoot(registry, b);
    }
}
