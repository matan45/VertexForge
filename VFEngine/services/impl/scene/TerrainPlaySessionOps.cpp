#include "TerrainPlaySession.hpp"
#include "TerrainPlayRules.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "resource/PathKey.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTile.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/terrain/TerrainStrokeEvents.hpp"
#include "../common/EditorPlayMode.hpp"
#include "print/Log.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

// VK-1978. Stop puts the scene of the editor back from a snapshot, and the snapshot holds no ground: the terrains are read
// from their files. That would drop unsaved work, so a terrain that has some is kept in memory over Play and Stop. What the
// game does to it meanwhile is remembered per tile and undone. All other terrains still come from their files.

namespace services
{
    namespace
    {
        using Kind = ::events::terrain::StrokeDataKind;

        std::string terrainFileOf(const components::TerrainComponent& component)
        {
            const std::string path = component.terrainRef.isValid() ? component.terrainRef.resolve() : std::string{};
            return path.empty() ? component.savePath : path;
        }
    }

    bool TerrainService::isAuthoringLocked() const
    {
        return isSaveLocked() || internal::isEditorInPlayMode();
    }

    bool TerrainService::isSaveRefused()
    {
        return internal::isEditorInPlayMode() || internal::isSceneLoadPending();
    }

    void TerrainService::keepUnsavedTerrain()
    {
        // An open stroke belongs to the work from before Play.
        finalizeTerrainStroke();
        if (!caveStrokeBefore.empty())
            finalizeCaveBrush();

        playSession.reset();
        auto session = std::make_unique<PlaySession>();

        auto& registry = scene::EntityRegistry::getRegistry();
        for (const auto& [terrainId, grid] : terrainGrids)
        {
            const EntityHandle terrainEntity{terrainId};
            const entt::entity entity = internal::fromHandle(terrainEntity);
            if (!registry.valid(entity) || !registry.all_of<components::TerrainComponent>(entity))
                continue;
            const auto& component = registry.get<components::TerrainComponent>(entity);
            const auto cacheIt = fileCaches.find(terrainId);
            const terrain::TerrainFileCache* fileCache =
                cacheIt != fileCaches.end() ? cacheIt->second.get() : nullptr;

            std::error_code ec;
            const TerrainUnsavedState state{
                .saveDirty = component.saveDirty,
                .hasDirtyTiles = fileCache && (fileCache->getDirtyCount() != 0 || fileCache->hasNewOrRemovedTiles()),
                .fileExists = !component.savePath.empty() && std::filesystem::exists(component.savePath, ec),
                .ownsSurfaceMask = ownsSurfaceMask(terrainId)};
            if (!mustOutlivePlay(state))
                continue;

            KeptTerrain& kept = session->terrains.emplace_back();
            kept.liveEntity = terrainEntity;
            if (const auto* uuid = registry.try_get<components::UUIDComponent>(entity))
                kept.entityUuid = uuid->id.getValue();
            kept.component = component;
            kept.component.saveDirty = state.saveDirty || state.hasDirtyTiles;
            if (const auto* collider = registry.try_get<components::TerrainColliderComponent>(entity))
                kept.collider = *collider;
            kept.ownsSurfaceMask = state.ownsSurfaceMask;
            for (const terrain::TerrainTile* tile : grid->getAllTiles())
                kept.tilesBeforePlay.insert(tile->coord);
            for (const auto* queue : {&unloadsAfterSave, &pendingSectorTileActions})
            {
                for (const PendingTileStreamAction& action : *queue)
                {
                    if (action.terrainEntityId != terrainId)
                        continue;
                    if (action.isLoad)
                        kept.tilesBeforePlay.insert(action.coord);
                    else
                        kept.tilesBeforePlay.erase(action.coord);
                }
            }
        }

        if (session->terrains.empty())
            return;
        session->foliagePalette = foliagePalette;
        session->foliageScatterProfile = foliageScatterProfile;
        playSession = std::move(session);
    }

    void TerrainService::rememberBeforeGame(const terrain::TerrainGrid* grid, const terrain::TerrainTile& tile,
                                            uint8_t kinds)
    {
        if (!playSession)
            return;

        const auto keptIt = std::ranges::find_if(playSession->terrains, [this, grid](const KeptTerrain& kept)
        {
            const auto gridIt = terrainGrids.find(kept.liveEntity.id);
            return gridIt != terrainGrids.end() && gridIt->second.get() == grid;
        });
        if (keptIt == playSession->terrains.end())
            return;

        KeptTerrain::TileBeforeGame& before = keptIt->beforeGame[tile.coord];
        if (!tile.hasHeightData() && isTileInFile(keptIt->liveEntity.id, tile.coord))
            before.isInFile = true;
        if (before.isInFile)
            return;

        const auto isNew = [&before, kinds](Kind kind)
        {
            if (!::events::terrain::hasStrokeKind(kinds, kind) ||
                ::events::terrain::hasStrokeKind(before.data.kinds, kind))
                return false;
            before.data.kinds |= ::events::terrain::strokeKindBit(kind);
            return true;
        };
        if (isNew(Kind::Heights))
            before.data.heightData = tile.heightData;
        if (isNew(Kind::Weights))
            before.data.weightMap = tile.weightMap;
        if (isNew(Kind::Holes))
            before.data.holeMask = tile.holeMask;
    }

    void TerrainService::parkIfKept(uint64_t terrainEntityId)
    {
        if (!playSession)
            return;
        const auto keptIt = std::ranges::find(playSession->terrains, EntityHandle{terrainEntityId},
                                              &KeptTerrain::liveEntity);
        if (keptIt == playSession->terrains.end())
            return;

        keptIt->liveEntity = EntityHandle::invalid();
        if (const auto it = terrainGrids.find(terrainEntityId); it != terrainGrids.end())
            keptIt->grid = std::move(it->second);
        if (const auto it = fileCaches.find(terrainEntityId); it != fileCaches.end())
            keptIt->fileCache = std::move(it->second);
        if (const auto it = worldStreamers.find(terrainEntityId); it != worldStreamers.end())
            keptIt->streamer = std::move(it->second);
        if (const auto it = plantFiles.find(terrainEntityId); it != plantFiles.end())
            keptIt->plants = std::move(it->second);
    }

    std::vector<EntityHandle> TerrainService::takeBackUnsavedTerrain()
    {
        // A scene that a script opens in Play has its terrains from their files.
        if (!playSession || internal::isEditorInPlayMode())
            return {};
        const std::unique_ptr<PlaySession> session = std::move(playSession);

        std::vector<EntityHandle> taken;
        for (KeptTerrain& kept : session->terrains)
        {
            const EntityHandle terrainEntity = findEntityOf(kept, taken);
            if (!terrainEntity.isValid() || !kept.grid)
            {
                vfLogError("TerrainService: The scene has no entity any more for the terrain {}. Its unsaved changes are lost",
                           kept.component.savePath.empty() ? "that was never saved" : kept.component.savePath);
                continue;
            }
            returnToScene(kept, terrainEntity);
            taken.push_back(terrainEntity);
        }
        if (taken.empty())
            return taken;

        setFoliagePalette(std::move(session->foliagePalette));
        setFoliageScatterProfile(std::move(session->foliageScatterProfile));
        foliagePaletteTakenBack = true;
        // Until a world opens this is a flat scene, and a terrain from a world has no streamer of its own.
        if (!worldModeActive)
            leftWorldMode = true;

        vfLogInfo("TerrainService: Kept the unsaved changes of {} terrain(s) over Play", taken.size());
        return taken;
    }

    EntityHandle TerrainService::findEntityOf(const KeptTerrain& kept, const std::vector<EntityHandle>& taken) const
    {
        const std::string keptFile = resource::foldedPathKey(terrainFileOf(kept.component));

        auto& registry = scene::EntityRegistry::getRegistry();
        EntityHandle sameFile;
        for (const auto [entity, component] : registry.view<components::TerrainComponent>().each())
        {
            const EntityHandle handle = internal::toHandle(entity);
            if (std::ranges::find(taken, handle) != taken.end())
                continue;
            const auto* uuid = registry.try_get<components::UUIDComponent>(entity);
            if (uuid && uuid->id.getValue() == kept.entityUuid)
                return handle;
            // A scene that comes from its file has another id: every load gives its terrains new entities.
            if (!sameFile.isValid() && !keptFile.empty() &&
                resource::foldedPathKey(terrainFileOf(component)) == keptFile)
                sameFile = handle;
        }
        return sameFile;
    }

    void TerrainService::returnToScene(KeptTerrain& kept, EntityHandle terrainEntity)
    {
        const uint64_t terrainId = terrainEntity.id;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity entity = internal::fromHandle(terrainEntity);

        registry.emplace_or_replace<components::TerrainComponent>(entity, kept.component);
        if (kept.collider)
            registry.emplace_or_replace<components::TerrainColliderComponent>(entity, *kept.collider);
        else
            registry.remove<components::TerrainColliderComponent>(entity);

        for (scene::Entity& child : scene::Entity(entity).getChildren())
        {
            if (child.hasComponent<components::TerrainTileComponent>())
                sceneGraph->removeEntity(child);
        }
        createTileEntities(terrainEntity, *kept.grid);

        terrainGrids[terrainId] = std::move(kept.grid);
        if (kept.fileCache)
            fileCaches[terrainId] = std::move(kept.fileCache);
        if (kept.streamer)
            worldStreamers[terrainId] = std::move(kept.streamer);
        plantFiles[terrainId] = std::move(kept.plants);
        tilesBeforePlay[terrainId] = std::move(kept.tilesBeforePlay);

        undoGameEdits(kept, terrainId);

        // The renderer dropped its copies when the scene was cleared.
        for (terrain::TerrainTile* tile : terrainGrids.at(terrainId)->getAllTiles())
        {
            tile->weightMapGPUDirty = true;
            tile->heightFieldGPUDirty = true;
            tile->billboardInstancesGPUDirty = tile->hasBillboardInstances();
            tile->foliageInstancesGPUDirty = tile->hasFoliageInstances();
            tile->caveGPUDirty = tile->hasCaveData();
        }
        if (kept.ownsSurfaceMask)
        {
            surfaceMaskOwner = terrainId;
            surfaceMaskAssignDirty.store(true, std::memory_order_release);
            surfaceMaskPixelsDirty.store(true, std::memory_order_release);
        }

        commitStreamingChanges(terrainEntity);
        publishTerrainCreated(terrainEntity, registry.get<components::TerrainComponent>(entity),
                              kept.component.terrainMaterialRef.resolve());
        if (kept.collider && kept.collider->hasCollider)
            addTerrainCollider(terrainEntity);
    }

    void TerrainService::undoGameEdits(KeptTerrain& kept, uint64_t terrainEntityId)
    {
        terrain::TerrainGrid* grid = terrainGrids.at(terrainEntityId).get();
        const auto cacheIt = fileCaches.find(terrainEntityId);

        std::vector<terrain::TileCoord> restored;
        for (auto& [coord, before] : kept.beforeGame)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
                continue; // it left memory in Play, and its file brings it back as it was

            const bool released = !tile->hasHeightData() && isTileInFile(terrainEntityId, coord);
            if (before.isInFile || released)
            {
                // By hand too: the file cache does not release a tile that a height layer has marked in Play.
                cacheIt->second->evictTileGeometry(*tile);
                tile->heightData.clear();
                tile->holeMask.clear();
                tile->weightMap = {};
                tile->topologyDirty = false;
                if (cacheIt->second->ensureHeightsLoaded(*tile))
                {
                    tile->setAllLODsDirty();
                    restored.push_back(coord);
                }
                else
                {
                    tile->isDirty = false;
                    tile->dirtyLODMask = 0;
                    tile->gpuDirtyLODMask = 0;
                }
                continue;
            }

            StrokeTileBefore& data = before.data;
            if (::events::terrain::hasStrokeKind(data.kinds, Kind::Heights))
            {
                tile->heightData = std::move(data.heightData);
                tile->setAllLODsDirty();
                restored.push_back(coord);
            }
            if (::events::terrain::hasStrokeKind(data.kinds, Kind::Holes))
            {
                tile->holeMask = std::move(data.holeMask);
                tile->topologyDirty = true;
                tile->setAllLODsDirty();
            }
            if (::events::terrain::hasStrokeKind(data.kinds, Kind::Weights))
            {
                tile->weightMap = std::move(data.weightMap);
                tile->weightMapDirty = true;
            }
            // No markTilesEdited(): the tile holds what it held before Play, and so do the marks for the next save.
        }

        // A tile under a height layer may have been composed next to the game's ground.
        recomposeAfterAuthoritativeEdit(grid, restored);
    }

    void TerrainService::restoreTilesBeforePlay()
    {
        for (const auto& [terrainId, before] : std::exchange(tilesBeforePlay, {}))
        {
            const auto gridIt = terrainGrids.find(terrainId);
            if (gridIt == terrainGrids.end())
                continue;

            for (const terrain::TerrainTile* tile : gridIt->second->getAllTiles())
            {
                if (!before.contains(tile->coord))
                    pendingSectorTileActions.push_back({terrainId, tile->coord, false});
            }
            for (const terrain::TileCoord& coord : before)
            {
                if (!gridIt->second->hasTile(coord))
                    pendingSectorTileActions.push_back({terrainId, coord, true});
            }
        }
    }
}
