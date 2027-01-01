#pragma once
#include "EditorSandbox.hpp"

namespace scene
{
    // The camera the game is seen through: the first primary camera that is active in the scene, else the first active
    // one. entt::null when there is none.
    inline entt::entity findGameCamera(const entt::registry& registry)
    {
        entt::entity firstActive = entt::null;
        const auto view = registry.view<const components::CameraComponent>();
        for (const entt::entity entity : view)
        {
            const bool isPrimary = view.get<const components::CameraComponent>(entity).isPrimary;
            if (!isPrimary && firstActive != entt::null)
                continue;
            if (!isActiveInScene(registry, entity))
                continue;
            if (isPrimary)
                return entity;
            firstActive = entity;
        }
        return firstActive;
    }
}
