#pragma once

#include "components/Components.hpp"
#include "scene/EntityRegistry.hpp"
#include <entt/entt.hpp>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <string>
#include <vector>

namespace services
{
    // The UUIDs of an entity and everything below it, a parent before its children.
    inline void collectSubtreeUUIDs(const entt::registry& registry, entt::entity entity, std::vector<uint64_t>& out)
    {
        if (entity == entt::null || !registry.valid(entity))
            return;

        if (const auto* uuidComp = registry.try_get<components::UUIDComponent>(entity))
            out.push_back(uuidComp->id.getValue());

        if (const auto* childrenComp = registry.try_get<components::ChildrenComponent>(entity))
        {
            for (const entt::entity child : childrenComp->children)
                collectSubtreeUUIDs(registry, child, out);
        }
    }

    // VK-1590: WorldSector::entityUUIDs is the PARSE-TIME ROOT list. It overstates reality
    // (entities whose spawn threw, or that were deduped away, stay in it) and understates it
    // (nested children are absent, SectorEntityLoader only records payload roots). This is what
    // actually exists: filtered and expanded.
    [[nodiscard]] inline std::vector<uint64_t> expandLiveUUIDs(const std::vector<uint64_t>& rootUUIDs)
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<uint64_t> live;
        live.reserve(rootUUIDs.size());
        for (const uint64_t uuid : rootUUIDs)
            collectSubtreeUUIDs(registry, scene::EntityRegistry::findByUUID(uuid), live);
        return live;
    }

    // VK-1845: for the log. json::value() throws for a name of another type; the spawn reports that entity.
    [[nodiscard]] inline std::string fileEntityName(const nlohmann::json& entityJson)
    {
        const auto name = entityJson.find("name");
        return name != entityJson.end() && name->is_string() ? name->get<std::string>() : "Unnamed";
    }
}
