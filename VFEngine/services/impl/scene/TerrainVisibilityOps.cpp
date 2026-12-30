#include "TerrainService.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/TerrainTile.hpp"
#include "../../data/EntityConversion.hpp"

namespace services
{
    std::vector<terrain::TerrainTile*> TerrainService::getRawVisibleTiles(
        const math::Frustum& frustum,
        const glm::vec3& cameraPosition)
    {
        std::vector<terrain::TerrainTile*> result;

        // VK-1745: the editor brushes rebuild colliders between ticks, through the same async path.
        lastColliderCameraPosition = cameraPosition;

        // VK-1624: drain script-driven terrain edits first. This is the once-per-frame terrain tick
        // and the only place the grid is mutated, so the seam weld and the collider submission the
        // edits deferred belong here rather than on the Scripts task that issued them; it is also
        // the only place the camera position exists, which the async collider path needs to pick a
        // physics LOD. Deliberately BEFORE the streaming block below: streamOutTile evicts tile
        // geometry, and it must not free heightData out from under a tile that still owes a
        // collider rebuild.
        drainRuntimeTerrainEdits(cameraPosition);

        const bool saving = saveInProgress.load(std::memory_order_acquire);
        if (!saving)
        {
            if (!worldModeActive && leftWorldMode)
                restoreFlatTerrainStreaming();
            unloadTilesBroughtInForSave();
        }

        // Process sector-driven terrain streaming (world mode) or standalone streaming
        if (worldModeActive)
        {
            processPendingSectorTileActions();
        }
        else if (!saving)
        {
            for (auto& [entityId, grid] : terrainGrids)
            {
                auto streamerIt = worldStreamers.find(entityId);
                if (streamerIt != worldStreamers.end() && streamerIt->second && streamerIt->second->isEnabled())
                {
                    auto cacheIt = fileCaches.find(entityId);
                    if (cacheIt != fileCaches.end() && cacheIt->second)
                    {
                        EntityHandle terrainHandle{entityId};
                        auto& comp = scene::EntityRegistry::getRegistry()
                            .get<components::TerrainComponent>(internal::fromHandle(terrainHandle));

                        streamerIt->second->update(
                            cameraPosition, comp.worldTileSize, *cacheIt->second, *grid, streamingActions);

                        for (const auto& action : streamingActions)
                        {
                            if (action.isLoad)
                                streamInTile(terrainHandle, action.coord.x, action.coord.z);
                            else
                                streamOutTile(terrainHandle, action.coord.x, action.coord.z);
                        }

                        if (!streamingActions.empty())
                            commitStreamingChanges(terrainHandle);
                    }
                }
            }
        }

        for (auto& [entityId, grid] : terrainGrids)
        {
            // The thread of a save reads the meshes. prepareSave() has rebuilt what was owed.
            if (!saving)
                grid->regenerateDirtyTiles(cameraPosition);

            // Submit async physics colliders for tiles that streamed in and now have height data
            if (!pendingPhysicsTiles.empty() && physicsProvider)
            {
                auto it = pendingPhysicsTiles.begin();
                while (it != pendingPhysicsTiles.end())
                {
                    if (it->first != entityId)
                    {
                        ++it;
                        continue;
                    }

                    auto* tile = grid->getTile(it->second);
                    if (!tile || !tile->hasHeightData())
                    {
                        ++it;
                        continue;
                    }

                    std::vector<float> physicsHeights;
                    auto info = buildTileColliderInfo(*tile, EntityHandle{entityId}, physicsHeights);

                    glm::vec3 tileCenter = tile->worldOrigin +
                        glm::vec3(tile->config.getVertexSpacing() * (tile->config.getVertexCount() - 1) * 0.5f,
                                   0.0f,
                                   tile->config.getVertexSpacing() * (tile->config.getVertexCount() - 1) * 0.5f);
                    float distance = glm::length(cameraPosition - tileCenter);

                    physicsProvider->submitAsyncTerrainTileCollider(EntityHandle{entityId}, info, distance);
                    it = pendingPhysicsTiles.erase(it);
                }
            }

            // Pump async collider completions and LOD transitions
            if (physicsProvider)
                physicsProvider->updatePhysicsColliderStreaming(cameraPosition);

            auto visibleTiles = grid->getVisibleTiles(frustum);
            const size_t resultBefore = result.size();

            if (distanceCullingEnabled_ && maxTerrainDistSq_ > 0.0f)
            {
                for (terrain::TerrainTile* tile : visibleTiles)
                {
                    if (!tile || !tile->isVisible)
                        continue;

                    glm::vec3 tileCenter = (tile->worldBounds.min + tile->worldBounds.max) * 0.5f;
                    glm::vec3 diff = tileCenter - cameraPosition;
                    float distSq = glm::dot(diff, diff);
                    if (distSq <= maxTerrainDistSq_)
                    {
                        result.push_back(tile);
                    }
                }
            }
            else
            {
                for (terrain::TerrainTile* tile : visibleTiles)
                {
                    if (tile && tile->isVisible)
                    {
                        result.push_back(tile);
                    }
                }
            }

            // VK-1613: the details panel printed a visibleTileCount that was only ever written 0 at
            // creation. This is the one place that knows the answer — and specifically the MAIN
            // camera path: secondary frustums (minimap, RTT) go through queryVisibleTiles instead, so
            // the number cannot flip between views frame to frame.
            {
                auto& registry = scene::EntityRegistry::getRegistry();
                entt::entity terrainEnt = internal::fromHandle(EntityHandle{entityId});
                if (registry.valid(terrainEnt) && registry.all_of<components::TerrainComponent>(terrainEnt))
                {
                    registry.get<components::TerrainComponent>(terrainEnt).visibleTileCount =
                        static_cast<uint32_t>(result.size() - resultBefore);
                }
            }
        }

        // VK-1584: proximity foliage colliders. Runs once per frame with the camera position; uses
        // ALL loaded tiles (not just frustum-visible ones — a tree behind the camera is still
        // collidable) and self-gates to play mode. No-op unless a FoliageType opts into collision.
        if (physicsProvider)
            foliagePhysicsActivator.update(cameraPosition, getAllLoadedTiles(), foliagePalette);

        return result;
    }

    std::vector<terrain::TerrainTile*> TerrainService::getAllLoadedTiles()
    {
        std::vector<terrain::TerrainTile*> result;

        for (auto& [entityId, grid] : terrainGrids)
        {
            for (auto* tile : grid->getAllTiles())
            {
                if (tile)
                {
                    result.push_back(tile);
                }
            }
        }

        return result;
    }

    std::vector<terrain::TerrainTile*> TerrainService::queryVisibleTiles(
        const math::Frustum& frustum,
        const glm::vec3& cameraPosition)
    {
        std::vector<terrain::TerrainTile*> result;

        for (auto& [entityId, grid] : terrainGrids)
        {
            // VK-1336: use non-mutating query so a secondary (minimap/RTT) camera's
            // frustum does not stomp the main camera's tile->isVisible flags. Callers
            // that need isVisible set (the main camera path) use getRawVisibleTiles.
            auto visible = grid->queryFrustumPure(frustum);

            if (distanceCullingEnabled_ && maxTerrainDistSq_ > 0.0f)
            {
                for (auto* tile : visible)
                {
                    glm::vec3 tileCenter = (tile->worldBounds.min + tile->worldBounds.max) * 0.5f;
                    glm::vec3 diff = tileCenter - cameraPosition;
                    float distSq = glm::dot(diff, diff);
                    if (distSq <= maxTerrainDistSq_)
                        result.push_back(tile);
                }
            }
            else
            {
                result.insert(result.end(), visible.begin(), visible.end());
            }
        }

        return result;
    }
}
