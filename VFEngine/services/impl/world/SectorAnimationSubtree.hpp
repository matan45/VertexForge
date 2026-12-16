#pragma once

#include "components/Components.hpp"
#include <entt/entt.hpp>
#include <vector>

namespace services
{
    // VK-1836: the entities of a streamed sector payload that own an animator: the payload root and
    // every descendant whose MeshComponent names a valid animatorRef, in pre-order (a parent before
    // its children, siblings in ChildrenComponent order). The loader's callbacks fire for the payload
    // root only, so the animation snapshot capture and restore walk this list, as VK-1746 does for
    // physics (SectorPhysicsSubtree.hpp). Header-only so the Tests project pins it
    // (test_animation_snapshot_bridge.cpp).
    [[nodiscard]] inline std::vector<entt::entity> collectSectorAnimatedEntities(const entt::registry& registry,
                                                                                 entt::entity root)
    {
        std::vector<entt::entity> animated;
        std::vector<entt::entity> stack{root};
        while (!stack.empty())
        {
            const entt::entity entity = stack.back();
            stack.pop_back();
            if (entity == entt::null || !registry.valid(entity))
                continue;

            if (const auto* mesh = registry.try_get<components::MeshComponent>(entity); mesh && mesh->animatorRef.isValid())
                animated.push_back(entity);

            if (const auto* children = registry.try_get<components::ChildrenComponent>(entity))
            {
                // Reversed onto the stack so the first child is visited first.
                for (auto it = children->children.rbegin(); it != children->children.rend(); ++it)
                    stack.push_back(*it);
            }
        }
        return animated;
    }
}
