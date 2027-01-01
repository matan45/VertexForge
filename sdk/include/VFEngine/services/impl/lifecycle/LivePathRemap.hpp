#pragma once

#include "asset/PathMoveRules.hpp"
#include "components/Components.hpp"

#include <entt/entt.hpp>
#include <span>
#include <string>
#include <utility>

namespace services
{
    // VK-1970: the components that keep a path as plain text. Everything else holds an AssetRef, which follows by itself.
    // Relative texts start at one of `folders`.
    inline void remapComponentPaths(entt::registry& registry, const asset::PathMoveMap& moved,
                                    std::span<const std::string> folders)
    {
        const auto follow = [&](std::string& path)
        {
            if (auto text = moved.movedText(path, folders))
                path = std::move(*text);
        };

        for (auto [entity, additive] : registry.view<components::AdditiveSceneComponent>().each())
            follow(additive.scenePath);
        for (auto [entity, prefab] : registry.view<components::PrefabInstanceComponent>().each())
            follow(prefab.sourcePrefabPath);
        for (auto [entity, script] : registry.view<components::ScriptComponent>().each())
        {
            for (components::ScriptEntry& entry : script.scripts)
                follow(entry.scriptPath);
        }
        for (auto [entity, terrain] : registry.view<components::TerrainComponent>().each())
        {
            follow(terrain.heightmapPath);
            follow(terrain.weightMapPath);
            follow(terrain.surfaceMaskPath);
        }
        for (auto [entity, grass] : registry.view<components::GrassComponent>().each())
        {
            for (vegetation::BillboardPaletteEntry& entry : grass.billboardPalette)
                follow(entry.texturePath);
            follow(grass.scatterProfilePath);
        }
        for (auto [entity, road] : registry.view<components::RoadSplineComponent>().each())
            follow(road.params.roadMaterialPath);
    }
}
