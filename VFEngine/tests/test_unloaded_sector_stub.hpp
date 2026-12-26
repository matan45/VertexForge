#pragma once

#include "data/WorldInspectionData.hpp"
#include "events/EventDispatcher.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <cstdint>
#include <vector>

// VK-1845: an open world as it is right after a scene_load, for the tests of tools that move one entity: one grid of
// 100 m sectors, and sector [2, 1] has a file that is not loaded. No sector lists any entity. The real world service
// is in test_world_service_fixture.hpp.
namespace test_unloaded_sector
{
    inline void openWorld()
    {
        auto& d = events::EventDispatcher::instance();
        d.registerQueryHandler<events::world::IsWorldModeQuery>([](const events::world::IsWorldModeQuery&) { return true; });
        d.registerQueryHandler<events::world::GetWorldGridsQuery>(
            [](const events::world::GetWorldGridsQuery&)
            {
                events::world::WorldGridInfo grid;
                grid.sectorConfig.sectorWorldSize = 100.0f;
                grid.sectorCount = 1;
                return std::vector<events::world::WorldGridInfo>{grid};
            });
        d.registerQueryHandler<events::world::GetWorldSectorsQuery>(
            [](const events::world::GetWorldSectorsQuery&)
            {
                services::WorldSectorSummary sector;
                sector.coord = world::SectorCoord(2, 1);
                sector.hasFile = true;
                return std::vector<services::WorldSectorSummary>{sector};
            });
        d.registerQueryHandler<events::world::GetEntitySectorQuery>(
            [](const events::world::GetEntitySectorQuery& query)
            {
                services::EntitySectorInfo info; // unassigned
                info.root = query.entity;
                return info;
            });
        d.registerQueryHandler<events::scene::GetEntityStreamingGridQuery>(
            [](const events::scene::GetEntityStreamingGridQuery&) { return uint8_t{0}; });
    }
}
