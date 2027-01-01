#pragma once
#include "../components/Components.hpp"

#include <entt/entt.hpp>
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scene
{
    // Sorts entities as the hierarchy panel lists them: a parent before its children, siblings in their order. Below no
    // `sceneRoot` they come last. The scene file keeps this order. A view and the entity indices do not: EnTT hands the
    // indices of destroyed entities out again, so every load turns them round.
    inline void sortByHierarchy(const entt::registry& registry, std::vector<entt::entity>& entities,
                                entt::entity sceneRoot = entt::null)
    {
        if (entities.size() < 2)
            return;

        // Read once per parent: hundreds of units may have the same name and the same parent.
        std::unordered_map<entt::entity, uint32_t> places;
        const auto placeOf = [&](entt::entity entity, entt::entity parent)
        {
            if (const auto known = places.find(entity); known != places.end())
                return known->second;
            if (const auto* siblings = registry.try_get<components::ChildrenComponent>(parent))
                for (size_t place = 0; place < siblings->children.size(); ++place)
                    places.emplace(siblings->children[place], static_cast<uint32_t>(place));
            return places.emplace(entity, 0u).first->second;
        };

        // The places from the top down. In front of them which tree it is: 0 is the scene.
        using Path = std::vector<uint32_t>;
        std::vector<std::pair<Path, entt::entity>> sorted;
        sorted.reserve(entities.size());
        for (const entt::entity entity : entities)
        {
            Path path;
            entt::entity top = entity;
            while (const auto* above = registry.try_get<components::ParentComponent>(top))
            {
                if (!registry.valid(above->parent))
                    break;
                path.push_back(placeOf(top, above->parent));
                top = above->parent;
            }
            path.push_back(top == sceneRoot ? 0u : static_cast<uint32_t>(entt::to_entity(top)) + 1u);
            std::ranges::reverse(path);
            sorted.emplace_back(std::move(path), entity);
        }
        std::ranges::sort(sorted);
        std::ranges::transform(sorted, entities.begin(), [](const auto& entry) { return entry.second; });
    }
}
