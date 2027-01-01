#include "TerrainService.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainSerializer.hpp"
#include "world/SectorAssignment.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace services
{
    namespace
    {
        // What the next tick rebuilds of a tile's meshes.
        struct MeshMarks
        {
            terrain::TileCoord coord;
            bool isDirty = false;
            bool edgeSyncDirty = false;
            uint8_t dirtyLODMask = 0;
        };

        std::vector<MeshMarks> readMeshMarks(terrain::TerrainGrid& grid)
        {
            std::vector<MeshMarks> marks;
            marks.reserve(grid.getTileCount());
            for (const terrain::TerrainTile* tile : grid.getAllTiles())
                marks.push_back({tile->coord, tile->isDirty, tile->edgeSyncDirty, tile->dirtyLODMask});
            return marks;
        }

        void restoreMeshMarks(terrain::TerrainGrid& grid, const std::vector<MeshMarks>& marks)
        {
            for (const MeshMarks& mark : marks)
            {
                if (terrain::TerrainTile* tile = grid.getTile(mark.coord))
                {
                    tile->isDirty = mark.isDirty;
                    tile->edgeSyncDirty = mark.edgeSyncDirty;
                    tile->dirtyLODMask = mark.dirtyLODMask;
                }
            }
        }
    }

    TileLoadContextResult TerrainService::prepareTileLoadContext(int32_t coordX, int32_t coordZ)
    {
        TileLoadContextResult result;
        terrain::TileCoord coord{coordX, coordZ};

        for (auto& [entityId, grid] : terrainGrids)
        {
            if (!grid->getTile(coord))
                continue;

            auto cacheIt = fileCaches.find(entityId);
            if (cacheIt == fileCaches.end() || !cacheIt->second)
                return result;

            auto& cache = *cacheIt->second;
            // During a save following the file would wait for its thread to finish writing.
            if (isSaveLocked() ? !cache.isIndexCurrent() : !cache.pollIndexCurrent())
            {
                result.askAgain = true;
                return result;
            }
            const auto& indexMap = cache.getIndexMap();
            auto indexIt = indexMap.find(coord);
            if (indexIt == indexMap.end())
                return result;

            if (indexIt->second.heightDataOffset == 0)
                return result;

            result.filePath = cache.getFilePath();
            result.indexEntry = indexIt->second;
            result.hasMeshletCache = cache.hasMeshletCache();
            result.valid = true;
            return result;
        }

        return result;
    }

    bool TerrainService::addTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ)
    {
        if (!terrainEntity.isValid())
            return false;
        if (isAuthoringLocked()) // the thread of a save walks the tiles
        {
            vfLogWarning("TerrainService: No tile can be added while a terrain save or load runs, or in Play");
            return false;
        }

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return false;

        auto& grid = *gridIt->second;
        terrain::TileCoord coord{tileX, tileZ};

        // Check if tile already exists
        if (grid.getTile(coord))
            return false;

        terrain::TerrainTile* tile = grid.addTile(coord);
        if (!tile)
            return false;

        // Track in file cache if one exists
        auto cacheIt = fileCaches.find(terrainEntity.id);
        if (cacheIt != fileCaches.end() && cacheIt->second)
        {
            cacheIt->second->addNewTileEntry(coord);
            plantFiles[terrainEntity.id].tileAddedOrRemoved(coord);
        }

        createTileEntity(terrainEntity, tile, tileX, tileZ);

        // Update TerrainComponent bounds
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity ent = internal::fromHandle(terrainEntity);
        if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
        {
            auto& comp = registry.get<components::TerrainComponent>(ent);
            int32_t minX, minZ, maxX, maxZ;
            grid.computeBounds(minX, minZ, maxX, maxZ);
            comp.gridMinX = minX;
            comp.gridMinZ = minZ;
            comp.gridMaxX = maxX;
            comp.gridMaxZ = maxZ;
            comp.activeTileCount = static_cast<uint32_t>(grid.getTileCount());
        }
        markUnsaved(terrainEntity.id);

        // Create physics body for the new tile if collider is active
        if (physicsProvider && physicsProvider->hasTerrainCollider(terrainEntity)
            && tile->hasHeightData())
        {
            std::vector<float> physicsHeights;
            auto info = buildTileColliderInfo(*tile, terrainEntity, physicsHeights);
            physicsProvider->addTerrainTileCollider(terrainEntity, info);
        }

        events::terrain::TerrainTileAddedNotification notification;
        notification.terrainEntity = terrainEntity;
        notification.tileX = tileX;
        notification.tileZ = tileZ;
        events::EventDispatcher::instance().publish(notification);

        vfLogInfo("TerrainService: Added tile ({}, {})", tileX, tileZ);
        return true;
    }

    bool TerrainService::removeTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ)
    {
        if (!terrainEntity.isValid())
            return false;
        if (isAuthoringLocked())
        {
            vfLogWarning("TerrainService: No tile can be removed while a terrain save or load runs, or in Play");
            return false;
        }

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return false;

        auto& grid = *gridIt->second;
        terrain::TileCoord coord{tileX, tileZ};

        if (!grid.getTile(coord))
            return false;

        // Remove single-tile physics body if collider is active
        if (physicsProvider && physicsProvider->hasTerrainCollider(terrainEntity))
        {
            physicsProvider->removeTerrainTileCollider(terrainEntity, tileX, tileZ);
            physicsProvider->removeCaveTileCollider(terrainEntity, tileX, tileZ);
        }

        // VK-1645: this is the DELIBERATE deletion path, as opposed to streamOutTile, so the
        // authoritative base block goes with the tile. Everywhere else it must survive -- the
        // base has no persistence until VK-1646, and dropping it on an unload would silently
        // destroy artist edits.
        grid.getHeightLayers().eraseBase(coord);

        // VK-1647: and un-claim it, so no layer is left naming a tile that owns no base. isCovered
        // is satisfied by EITHER a base or a claim, so a claimed-but-baseless coord reads as
        // covered forever: recomposeTile refuses it, while normalizeDerivedSeams still welds its
        // boundary column -- and a covered<->covered weld averages in the neighbour's composed
        // value, so another layer's corridor bleeds into a plane nothing can rebuild. It survives a
        // save too, because `affected` and the base index are persisted independently.
        grid.getHeightLayers().dropCoordFromLayers(coord);

        // Remove from grid (clears neighbor refs, marks neighbors dirty)
        grid.removeTile(coord);

        // Remove from file cache
        auto cacheIt = fileCaches.find(terrainEntity.id);
        if (cacheIt != fileCaches.end() && cacheIt->second)
        {
            cacheIt->second->removeEntry(coord);
            plantFiles[terrainEntity.id].tileAddedOrRemoved(coord);
        }

        // Find and destroy the child tile entity
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity parentEnt = internal::fromHandle(terrainEntity);
        if (registry.valid(parentEnt) && registry.all_of<components::ChildrenComponent>(parentEnt))
        {
            const auto& children = registry.get<components::ChildrenComponent>(parentEnt).children;
            for (auto childEnt : children)
            {
                if (!registry.valid(childEnt) ||
                    !registry.all_of<components::TerrainTileComponent>(childEnt))
                    continue;

                const auto& tc = registry.get<components::TerrainTileComponent>(childEnt);
                if (tc.tileX == tileX && tc.tileZ == tileZ)
                {
                    scene::Entity tileEntity(childEnt);
                    sceneGraph->removeEntity(tileEntity);
                    break;
                }
            }
        }

        // Update TerrainComponent bounds
        if (registry.valid(parentEnt) && registry.all_of<components::TerrainComponent>(parentEnt))
        {
            auto& comp = registry.get<components::TerrainComponent>(parentEnt);
            int32_t minX, minZ, maxX, maxZ;
            grid.computeBounds(minX, minZ, maxX, maxZ);
            comp.gridMinX = minX;
            comp.gridMinZ = minZ;
            comp.gridMaxX = maxX;
            comp.gridMaxZ = maxZ;
            comp.activeTileCount = static_cast<uint32_t>(grid.getTileCount());
        }
        markUnsaved(terrainEntity.id);

        events::terrain::TerrainTileRemovedNotification notification;
        notification.terrainEntity = terrainEntity;
        notification.tileX = tileX;
        notification.tileZ = tileZ;
        events::EventDispatcher::instance().publish(notification);

        vfLogInfo("TerrainService: Removed tile ({}, {})", tileX, tileZ);
        return true;
    }

    bool TerrainService::streamInTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ)
    {
        if (!terrainEntity.isValid())
            return false;

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return false;

        auto& grid = *gridIt->second;
        terrain::TileCoord coord{tileX, tileZ};

        if (grid.getTile(coord))
            return false;

        terrain::TerrainTile* tile = grid.addTileFromFile(coord);
        if (!tile)
            return false;

        // Note: saveDirty is intentionally NOT set here. Streamed-in tiles are
        // transient copies loaded from an already-saved file, not user modifications.

        // VK-1579: foliage rides terrain-tile streaming, exactly like billboard vegetation. Packed
        // FoliageInstance data is entity-free (no MeshComponent): it renders solely via
        // FramePreparationSystem::collectFoliage, which walks resident tiles. Streaming a tile out
        // frees it via grid.removeTile() (the collector then prunes the tile's GPU cache).
        if (const auto cacheIt = fileCaches.find(terrainEntity.id); cacheIt != fileCaches.end() && cacheIt->second)
        {
            TerrainPlantFiles& plants = plantFiles[terrainEntity.id];
            plants.read(PlantKind::Vegetation, *tile, *cacheIt->second);
            plants.read(PlantKind::Foliage, *tile, *cacheIt->second);
        }

        finishStreamedTile(terrainEntity, *tile);
        return true;
    }

    void TerrainService::finishStreamedTile(EntityHandle terrainEntity, terrain::TerrainTile& tile)
    {
        const int32_t tileX = tile.coord.x;
        const int32_t tileZ = tile.coord.z;
        createTileEntity(terrainEntity, &tile, tileX, tileZ);

        // Queue physics body creation for after height data is loaded
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity parentEnt = internal::fromHandle(terrainEntity);
        if (physicsProvider && registry.valid(parentEnt) &&
            registry.all_of<components::TerrainColliderComponent>(parentEnt))
        {
            const auto& cc = registry.get<components::TerrainColliderComponent>(parentEnt);
            if (cc.hasCollider)
                pendingPhysicsTiles.push_back({terrainEntity.id, {tileX, tileZ}});
        }

        events::terrain::TerrainTileAddedNotification notification;
        notification.terrainEntity = terrainEntity;
        notification.tileX = tileX;
        notification.tileZ = tileZ;
        notification.isStreamed = true;
        events::EventDispatcher::instance().publish(notification);
    }

    bool TerrainService::streamOutTile(EntityHandle terrainEntity, int32_t tileX, int32_t tileZ)
    {
        if (!terrainEntity.isValid())
            return false;

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return false;

        auto& grid = *gridIt->second;
        terrain::TileCoord coord{tileX, tileZ};

        if (!grid.getTile(coord))
            return false;

        // Safety net: refuse to unload tiles with unsaved brush modifications
        auto cacheIt = fileCaches.find(terrainEntity.id);
        if (cacheIt != fileCaches.end() && cacheIt->second
            && cacheIt->second->isTileDirty(coord))
        {
            vfLogWarning("streamOutTile: refusing to unload dirty tile ({}, {})", tileX, tileZ);
            return false;
        }
        if (!isTileInFile(terrainEntity.id, coord))
            return false; // VK-1845: it exists only in memory

        // Remove physics bodies for this tile (surface + cave)
        if (physicsProvider && physicsProvider->hasTerrainCollider(terrainEntity))
        {
            physicsProvider->removeTerrainTileCollider(terrainEntity, tileX, tileZ);
            physicsProvider->removeCaveTileCollider(terrainEntity, tileX, tileZ);
        }

        // Remove from pending queue if it was waiting for height data
        pendingPhysicsTiles.erase(
            std::remove_if(pendingPhysicsTiles.begin(), pendingPhysicsTiles.end(),
                [&](const auto& p) {
                    return p.first == terrainEntity.id && p.second.x == tileX && p.second.z == tileZ;
                }),
            pendingPhysicsTiles.end());

        grid.removeTile(coord);
        plantFiles[terrainEntity.id].tileUnloaded(coord, *cacheIt->second);

        // Note: saveDirty is intentionally NOT set here. Streaming out a tile
        // does not alter the saved file — the tile data remains on disk.

        // Find and destroy the child tile entity
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity parentEnt = internal::fromHandle(terrainEntity);
        if (registry.valid(parentEnt) && registry.all_of<components::ChildrenComponent>(parentEnt))
        {
            const auto& children = registry.get<components::ChildrenComponent>(parentEnt).children;
            for (auto childEnt : children)
            {
                if (!registry.valid(childEnt) ||
                    !registry.all_of<components::TerrainTileComponent>(childEnt))
                    continue;

                const auto& tc = registry.get<components::TerrainTileComponent>(childEnt);
                if (tc.tileX == tileX && tc.tileZ == tileZ)
                {
                    scene::Entity tileEntity(childEnt);
                    sceneGraph->removeEntity(tileEntity);
                    break;
                }
            }
        }

        events::terrain::TerrainTileRemovedNotification notification;
        notification.terrainEntity = terrainEntity;
        notification.tileX = tileX;
        notification.tileZ = tileZ;
        notification.isStreamed = true;
        events::EventDispatcher::instance().publish(notification);

        return true;
    }

    void TerrainService::commitStreamingChanges(EntityHandle terrainEntity)
    {
        if (!terrainEntity.isValid())
            return;

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity ent = internal::fromHandle(terrainEntity);
        if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
        {
            auto& comp = registry.get<components::TerrainComponent>(ent);
            int32_t minX, minZ, maxX, maxZ;
            gridIt->second->computeBounds(minX, minZ, maxX, maxZ);
            comp.gridMinX = minX;
            comp.gridMinZ = minZ;
            comp.gridMaxX = maxX;
            comp.gridMaxZ = maxZ;
            comp.activeTileCount = static_cast<uint32_t>(gridIt->second->getTileCount());
        }
    }

    void TerrainService::dropPendingTileActions(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        const auto isInSector = [&](const PendingTileStreamAction& action)
        {
            const auto gridIt = terrainGrids.find(action.terrainEntityId);
            return gridIt == terrainGrids.end() ||
                   world::tileOriginToSectorCoord(action.coord.x, action.coord.z,
                                                  gridIt->second->getTileConfig().worldTileSize, config) == coord;
        };
        std::erase_if(pendingSectorTileActions, isInSector);
        std::erase_if(unloadsAfterSave, isInSector);
    }

    void TerrainService::onSectorActivated(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        dropPendingTileActions(coord, config);

        for (auto& [entityId, grid] : terrainGrids)
        {
            auto cacheIt = fileCaches.find(entityId);
            if (cacheIt == fileCaches.end() || !cacheIt->second)
                continue;

            auto& fileCache = *cacheIt->second;
            const auto range = world::sectorTileRange(coord, grid->getTileConfig().worldTileSize, config);

            for (int32_t tx = range.minX; tx < range.endX; ++tx)
            {
                for (int32_t tz = range.minZ; tz < range.endZ; ++tz)
                {
                    terrain::TileCoord tileCoord{tx, tz};
                    if (!grid->hasTile(tileCoord) && fileCache.hasCoord(tileCoord))
                    {
                        pendingSectorTileActions.push_back({entityId, tileCoord, true});
                    }
                }
            }
        }
    }

    void TerrainService::onSectorDeactivated(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        dropPendingTileActions(coord, config);

        for (auto& [entityId, grid] : terrainGrids)
        {
            const auto range = world::sectorTileRange(coord, grid->getTileConfig().worldTileSize, config);

            for (int32_t tx = range.minX; tx < range.endX; ++tx)
            {
                for (int32_t tz = range.minZ; tz < range.endZ; ++tz)
                {
                    terrain::TileCoord tileCoord{tx, tz};
                    if (grid->hasTile(tileCoord))
                        pendingSectorTileActions.push_back({entityId, tileCoord, false});
                }
            }
        }
    }

    void TerrainService::processPendingSectorTileActions()
    {
        if (pendingSectorTileActions.empty())
            return;

        if (saveInProgress.load(std::memory_order_acquire))
            return;

        int loadsRemaining = cachedStreamingConfig.maxTerrainLoadsPerFrame;
        int unloadsRemaining = cachedStreamingConfig.maxTerrainUnloadsPerFrame;

        std::unordered_set<uint64_t> changedTerrains;

        auto it = pendingSectorTileActions.begin();
        while (it != pendingSectorTileActions.end())
        {
            if (it->isLoad && loadsRemaining <= 0)
            {
                ++it;
                continue;
            }
            if (!it->isLoad && unloadsRemaining <= 0)
            {
                ++it;
                continue;
            }

            EntityHandle handle{it->terrainEntityId};
            bool success = false;

            if (it->isLoad)
            {
                success = streamInTile(handle, it->coord.x, it->coord.z);
                if (success)
                    --loadsRemaining;
            }
            else if (hasUnsavedTile(it->terrainEntityId, it->coord))
            {
                unloadsAfterSave.push_back(*it);
            }
            else
            {
                success = streamOutTile(handle, it->coord.x, it->coord.z);
                if (success)
                    --unloadsRemaining;
            }

            if (success)
                changedTerrains.insert(it->terrainEntityId);

            // VK-1845: also when it failed, for no later frame can do better: the tile is there already (or gone), or
            // lost its terrain. The next event of its sector looks at it again.
            it = pendingSectorTileActions.erase(it);
        }

        for (uint64_t terrainId : changedTerrains)
        {
            commitStreamingChanges(EntityHandle{terrainId});
        }
    }

    void TerrainService::activateTilesForLoadedSectors()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        bool isWorld = dispatcher.query(::events::world::IsWorldModeQuery{});
        worldModeActive = isWorld;
        if (!isWorld)
            return;
        leftWorldMode = false;

        cachedSectorConfig = dispatcher.query(::events::world::GetSectorConfigQuery{});
        cachedStreamingConfig = dispatcher.query(::events::world::GetWorldStreamingStatsQuery{});

        auto loadedCoords = dispatcher.query(::events::world::GetLoadedSectorCoordsQuery{});
        for (const auto& coord : loadedCoords)
        {
            onSectorActivated(coord, cachedSectorConfig);
        }
    }

    void TerrainService::restoreFlatTerrainStreaming()
    {
        leftWorldMode = false;
        tilesBeforePlay.clear();

        std::vector<uint64_t> terrainIds;
        for (const auto& [entityId, grid] : terrainGrids)
            terrainIds.push_back(entityId);

        for (const uint64_t entityId : terrainIds)
        {
            auto& streamer = worldStreamers[entityId];
            if (!streamer)
            {
                const terrain::TerrainStreamingConfig saved = persistedStreamingConfig(entityId);
                streamer = std::make_unique<terrain::TerrainWorldStreamer>(terrain::StreamingConfig{
                    saved.loadRadius, saved.unloadRadius, saved.maxLoadsPerFrame, saved.maxUnloadsPerFrame});
                streamer->setEnabled(saved.enabled);
            }

            // A terrain that does not stream has every tile in memory, and the sectors unloaded some.
            if (!streamer->isEnabled())
                loadAllTiles(EntityHandle{entityId});
        }
    }

    void TerrainService::unloadTilesBroughtInForSave()
    {
        bool anyInWorld = false;
        for (auto& [entityId, plants] : plantFiles)
        {
            const std::vector<terrain::TileCoord> coords = plants.takeTilesBroughtInForSave();
            const auto gridIt = terrainGrids.find(entityId);
            const auto cacheIt = fileCaches.find(entityId);
            if (coords.empty() || gridIt == terrainGrids.end() || cacheIt == fileCaches.end() || !cacheIt->second)
                continue;

            // Streaming can have been switched off during the save, and then every tile stays.
            const auto streamerIt = worldStreamers.find(entityId);
            const bool streams = worldModeActive || (streamerIt != worldStreamers.end() && streamerIt->second &&
                                                     streamerIt->second->isEnabled());
            const EntityHandle terrainHandle{entityId};
            anyInWorld = anyInWorld || worldModeActive;

            // prepareSave() built the meshes beside these tiles with the right borders, so they stay as they are.
            // Rebuilding all of them in this frame would stall it.
            const std::vector<MeshMarks> marks = readMeshMarks(*gridIt->second);
            for (const terrain::TileCoord& coord : coords)
            {
                terrain::TerrainTile* tile = gridIt->second->getTile(coord);
                if (!tile)
                    continue;
                if (streams && !cacheIt->second->isTileDirty(coord) && streamOutTile(terrainHandle, coord.x, coord.z))
                    continue;
                plants.readIfMissing(PlantKind::Vegetation, *tile, *cacheIt->second);
                plants.readIfMissing(PlantKind::Foliage, *tile, *cacheIt->second);
                finishStreamedTile(terrainHandle, *tile);
                if (worldModeActive)
                    pendingSectorTileActions.push_back({entityId, coord, false}); // its sector is not loaded
            }
            restoreMeshMarks(*gridIt->second, marks);
            commitStreamingChanges(terrainHandle);
        }

        // A sector that became active during the save found its tiles in memory and asked for none. This also takes back
        // what was queued above for its tiles.
        if (anyInWorld)
            activateTilesForLoadedSectors();
    }

    bool TerrainService::hasUnsavedTile(uint64_t terrainEntityId, const terrain::TileCoord& coord) const
    {
        const auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end() || !gridIt->second->hasTile(coord))
            return false;
        const auto cacheIt = fileCaches.find(terrainEntityId);
        return !isTileInFile(terrainEntityId, coord) || cacheIt->second->isTileDirty(coord);
    }

    bool TerrainService::isTileInFile(uint64_t terrainEntityId, const terrain::TileCoord& coord) const
    {
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt == fileCaches.end() || !cacheIt->second)
            return false;
        const auto& index = cacheIt->second->getIndexMap();
        const auto entryIt = index.find(coord);
        return entryIt != index.end() && entryIt->second.heightDataOffset != 0;
    }

    void TerrainService::loadAllTiles(EntityHandle terrainEntity)
    {
        if (!terrainEntity.isValid())
            return;
        if (isSaveLocked())
        {
            vfLogWarning("TerrainService: The tiles cannot be loaded while a terrain save or load runs");
            return;
        }

        auto cacheIt = fileCaches.find(terrainEntity.id);
        if (cacheIt == fileCaches.end() || !cacheIt->second)
            return;

        auto gridIt = terrainGrids.find(terrainEntity.id);
        if (gridIt == terrainGrids.end())
            return;

        auto& grid = *gridIt->second;
        auto& fileCache = *cacheIt->second;

        // Disable streaming so tiles won't be unloaded again
        auto streamerIt = worldStreamers.find(terrainEntity.id);
        if (streamerIt != worldStreamers.end() && streamerIt->second && streamerIt->second->isEnabled())
        {
            streamerIt->second->setEnabled(false);
            markUnsaved(terrainEntity.id);
        }

        fileCache.forEachSavedCoord([&](const terrain::TileCoord& coord)
        {
            if (!grid.hasTile(coord))
            {
                streamInTile(terrainEntity, coord.x, coord.z);
            }
        });

        commitStreamingChanges(terrainEntity);
    }
}
