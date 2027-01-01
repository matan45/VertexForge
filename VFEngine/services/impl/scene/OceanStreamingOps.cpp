#include "OceanService.hpp"
#include "../../../utilities/water/WaterTileGrid.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include <utility>

namespace services
{
    const water::WaterTileGrid* OceanService::getWaterTileGrid() const
    {
        return waterTileGrid.get();
    }

    void OceanService::dropPendingTileActions(const world::SectorCoord& coord, int32_t tilesPerSector)
    {
        std::erase_if(pendingSectorTileActions, [&](const PendingWaterTileAction& action)
        {
            return action.coord.x >= coord.x * tilesPerSector && action.coord.x < (coord.x + 1) * tilesPerSector &&
                   action.coord.z >= coord.z * tilesPerSector && action.coord.z < (coord.z + 1) * tilesPerSector;
        });
    }

    void OceanService::onSectorActivated(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        if (!oceanEntity.isValid())
            return;

        int32_t tps = config.tilesPerSector;
        std::lock_guard<std::mutex> lock(pendingActionsMutex);
        dropPendingTileActions(coord, tps);

        for (int32_t tx = coord.x * tps; tx < (coord.x + 1) * tps; ++tx)
        {
            for (int32_t tz = coord.z * tps; tz < (coord.z + 1) * tps; ++tz)
            {
                terrain::TileCoord tileCoord{tx, tz};
                if (clearTiles || !waterTileGrid->hasTile(tileCoord))
                {
                    pendingSectorTileActions.push_back({tileCoord, true});
                }
            }
        }
    }

    void OceanService::onSectorDeactivated(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        if (!oceanEntity.isValid())
            return;

        int32_t tps = config.tilesPerSector;
        std::lock_guard<std::mutex> lock(pendingActionsMutex);
        dropPendingTileActions(coord, tps);

        for (int32_t tx = coord.x * tps; tx < (coord.x + 1) * tps; ++tx)
        {
            for (int32_t tz = coord.z * tps; tz < (coord.z + 1) * tps; ++tz)
            {
                terrain::TileCoord tileCoord{tx, tz};
                if (waterTileGrid->hasTile(tileCoord))
                {
                    pendingSectorTileActions.push_back({tileCoord, false});
                }
            }
        }
    }

    void OceanService::processPendingSectorTileActions()
    {
        const float waterHeight = getBaseWaterHeight();
        int loadsRemaining = 16;
        int unloadsRemaining = 16;

        // Under the lock to the end: the main thread reads the tiles, and drops actions that no longer hold.
        std::lock_guard<std::mutex> lock(pendingActionsMutex);
        if (std::exchange(clearTiles, false))
            waterTileGrid->clear();

        std::erase_if(pendingSectorTileActions, [&](const PendingWaterTileAction& action)
        {
            int& remaining = action.isLoad ? loadsRemaining : unloadsRemaining;
            if (remaining == 0)
                return false;
            --remaining;
            if (action.isLoad)
                waterTileGrid->addTile(action.coord, waterHeight);
            else
                waterTileGrid->removeTile(action.coord);
            return true;
        });
    }

    void OceanService::leaveWorldMode()
    {
        worldModeActive = false;
        std::lock_guard<std::mutex> lock(pendingActionsMutex);
        pendingSectorTileActions.clear();
        clearTiles = true; // the render thread may be reading them
    }

    void OceanService::activateWaterTilesForLoadedSectors()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        if (!dispatcher.query(::events::world::IsWorldModeQuery{}))
        {
            leaveWorldMode();
            return;
        }
        worldModeActive = true;

        cachedSectorConfig = dispatcher.query(::events::world::GetSectorConfigQuery{});

        auto loadedCoords = dispatcher.query(::events::world::GetLoadedSectorCoordsQuery{});
        for (const auto& coord : loadedCoords)
        {
            onSectorActivated(coord, cachedSectorConfig);
        }

        // Initial load uses the same per-frame throttle — no special bypass
        // Tiles will stream in over multiple frames via processPendingSectorTileActions()
    }
}
