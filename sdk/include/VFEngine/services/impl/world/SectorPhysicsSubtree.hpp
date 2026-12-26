#pragma once

#include "components/Components.hpp"
#include <entt/entt.hpp>
#include <vector>

namespace services
{
    // VK-1746: the entities of a streamed sector payload that own a physics body: the payload root
    // and every descendant with a RigidBodyComponent or a ColliderComponent, in pre-order (a parent
    // before its children, siblings in ChildrenComponent order). A sector payload nests its children
    // in the root's JSON, and the loader's post-load callback fires for the root only, so a body
    // made from the root alone left every child collider (a road's chunks) without collision.
    // Header-only so the Tests project pins it (test_sector_physics_subtree.cpp).
    [[nodiscard]] inline std::vector<entt::entity> collectSectorPhysicsBodyEntities(const entt::registry& registry,
                                                                                    entt::entity root)
    {
        std::vector<entt::entity> bodies;
        std::vector<entt::entity> stack{root};
        while (!stack.empty())
        {
            const entt::entity entity = stack.back();
            stack.pop_back();
            if (entity == entt::null || !registry.valid(entity))
                continue;

            if (registry.any_of<components::RigidBodyComponent, components::ColliderComponent>(entity))
                bodies.push_back(entity);

            if (const auto* children = registry.try_get<components::ChildrenComponent>(entity))
            {
                // Reversed onto the stack so the first child is visited first.
                for (auto it = children->children.rbegin(); it != children->children.rend(); ++it)
                    stack.push_back(*it);
            }
        }
        return bodies;
    }
}
