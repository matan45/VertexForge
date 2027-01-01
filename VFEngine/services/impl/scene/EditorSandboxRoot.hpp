#pragma once
#include "../../data/EntityConversion.hpp"
#include "components/Components.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/SceneGraphSystem.hpp"

namespace services::internal
{
    // Tags the root of a prefab or UI layer that a window opens, or gives it back to the scene. While it is open its root
    // is inactive, so that nothing draws it, and outside the scene's tree, so that a cleared scene (Stop, New, Load) does
    // not take the unsaved edits with it. Without a scene graph an untagged root stays outside.
    template <typename Tag>
    bool markEditorSandbox(scene::SceneGraphSystem* sceneGraph, EntityHandle handle, bool tagged)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!isValidHandle(handle, registry))
            return false;

        const entt::entity entity = fromHandle(handle);
        if (registry.all_of<Tag>(entity) == tagged)
            return true;

        scene::Entity root(entity);
        auto* name = registry.try_get<components::NameComponent>(entity);
        if (tagged)
        {
            registry.emplace<Tag>(entity).authoredActive = !name || name->isActive;
            if (name)
                name->isActive = false;
            scene::Entity parent = root.getParent();
            if (parent.isAlive())
                parent.removeChildren(root);
        }
        else
        {
            if (name)
                name->isActive = registry.get<Tag>(entity).authoredActive;
            registry.remove<Tag>(entity);
            if (sceneGraph && !registry.all_of<components::ParentComponent>(entity))
                sceneGraph->GetRoot().addChildren(root);
        }

        if (auto* transform = registry.try_get<components::TransformComponent>(entity))
            transform->isDirty = true;
        return true;
    }
}
