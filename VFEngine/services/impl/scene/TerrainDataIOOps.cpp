#include "TerrainService.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/TerrainWeightMapAsset.hpp"
#include "vegetation/VegetationSerializer.hpp"
#include "vegetation/ScatterProfileSerialization.hpp" // VK-1585 foliage scatter sidecar
#include "foliage/FoliageSerializer.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "resource/VirtualFileSystem.hpp"
#include <asset/AssetRef.hpp>
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/vegetation/GrassEvents.hpp"
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace services
{
    bool TerrainService::saveWeightMaps(uint64_t terrainEntityId, const std::string& path)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false;

        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
        {
            vfLogError("TerrainService: No terrain grid for entity {}", terrainEntityId);
            return false;
        }

        auto allTiles = gridIt->second->getAllTiles();
        if (allTiles.empty())
        {
            vfLogWarning("TerrainService: No tiles to save weight maps for");
            return true;
        }

        uint32_t resolution = allTiles[0]->config.getVertexCount();

        std::string materialPath;
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});
        if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
        {
            materialPath = registry.get<components::TerrainComponent>(ent).terrainMaterialRef.resolve();
        }

        std::unordered_map<terrain::TileCoord, terrain::TileWeightMapData, terrain::TileCoordHash> tileWeights;
        for (const auto* tile : allTiles)
        {
            if (tile->hasWeightMap())
            {
                tileWeights.emplace(tile->coord, tile->weightMap);
            }
        }

        return terrain::TerrainWeightMapAsset::save(path, tileWeights, resolution, materialPath);
    }

    bool TerrainService::loadWeightMaps(uint64_t terrainEntityId, const std::string& path)
    {
        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
        {
            vfLogError("TerrainService: No terrain grid for entity {}", terrainEntityId);
            return false;
        }

        std::string materialPath;
        auto loadedWeights = terrain::TerrainWeightMapAsset::load(path, &materialPath);
        if (loadedWeights.empty())
        {
            return false;
        }

        bool changed = false;
        bool complete = true;
        if (!materialPath.empty())
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});
            if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
            {
                const auto newRef = asset::AssetRef::fromPath(materialPath);
                changed = registry.get<components::TerrainComponent>(ent).terrainMaterialRef != newRef;
                setTerrainMaterial(EntityHandle{terrainEntityId}, newRef);
                syncWeightMapLayerCount(terrainEntityId, materialPath);
            }
        }

        const auto cacheIt = fileCaches.find(terrainEntityId);
        const auto fileCache = cacheIt != fileCaches.end() ? cacheIt->second : nullptr;
        auto allTiles = gridIt->second->getAllTiles();
        uint32_t loadedCount = 0;

        for (auto* tile : allTiles)
        {
            auto it = loadedWeights.find(tile->coord);
            if (it != loadedWeights.end())
            {
                if (it->second.resolution == tile->config.getVertexCount())
                {
                    // Of a tile that was released from memory all data comes back at once, and would replace the weights.
                    if (fileCache && !fileCache->ensureHeightsLoaded(*tile))
                    {
                        vfLogError("TerrainService: Tile ({}, {}) cannot be read, so it keeps its weight map",
                                   tile->coord.x, tile->coord.z);
                        complete = false;
                        continue;
                    }
                    tile->weightMap = std::move(it->second);
                    tile->weightMapDirty = true;
                    tile->weightMapGPUDirty = true;
                    if (fileCache)
                        fileCache->markDirty(tile->coord);
                    loadedCount++;
                }
                else
                {
                    vfLogWarning("TerrainService: Weight map resolution mismatch for tile ({}, {}): "
                                 "expected {}, got {}",
                                 tile->coord.x, tile->coord.z,
                                 tile->config.getVertexCount(), it->second.resolution);
                }
            }
        }

        if (changed || loadedCount > 0)
            markUnsaved(terrainEntityId);

        vfLogInfo("TerrainService: Loaded weight maps for {} of {} tiles", loadedCount, allTiles.size());
        return complete;
    }

    uint32_t TerrainService::loadTilePlants(PlantKind kind, uint64_t terrainEntityId)
    {
        const auto gridIt = terrainGrids.find(terrainEntityId);
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (gridIt == terrainGrids.end() || cacheIt == fileCaches.end() || !cacheIt->second)
            return 0;

        TerrainPlantFiles& plants = plantFiles[terrainEntityId];
        uint32_t loadedCount = 0;
        for (terrain::TerrainTile* tile : gridIt->second->getAllTiles())
        {
            if (tile && plants.read(kind, *tile, *cacheIt->second) &&
                (kind == PlantKind::Vegetation ? tile->hasBillboardInstances() : tile->hasFoliageInstances()))
                loadedCount++;
        }
        return loadedCount;
    }

    bool TerrainService::canEditPlants(PlantKind kind, uint64_t terrainEntityId, terrain::TerrainTile& tile)
    {
        if (isAuthoringLocked())
            return false;

        const auto plantsIt = plantFiles.find(terrainEntityId);
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (plantsIt == plantFiles.end() || cacheIt == fileCaches.end() || !cacheIt->second)
            return true; // never saved, so everything is in memory
        return plantsIt->second.readForEdit(kind, tile, *cacheIt->second);
    }

    terrain::TerrainTile* TerrainService::findTileForPlantEdit(PlantKind kind, const terrain::TileCoord& coord,
                                                               uint64_t& terrainEntityId)
    {
        for (const auto& [entityId, grid] : terrainGrids)
        {
            if (terrain::TerrainTile* tile = grid->getTile(coord))
            {
                terrainEntityId = entityId;
                return canEditPlants(kind, entityId, *tile) ? tile : nullptr;
            }
        }
        return nullptr;
    }

    void TerrainService::onPlantsEdited(PlantKind kind, uint64_t terrainEntityId, terrain::TerrainTile& tile)
    {
        if (kind == PlantKind::Vegetation)
        {
            tile.billboardInstancesDirty = true;
            tile.billboardInstancesGPUDirty = true;
        }
        else
        {
            tile.foliageInstancesDirty = true;
            tile.foliageInstancesGPUDirty = true;
        }

        if (const auto cacheIt = fileCaches.find(terrainEntityId); cacheIt != fileCaches.end() && cacheIt->second)
            cacheIt->second->markPlantsDirty(tile.coord);

        markUnsaved(terrainEntityId);
    }

    void TerrainService::clearUnloadedPlants(PlantKind kind)
    {
        for (const auto& [entityId, grid] : terrainGrids)
        {
            const auto cacheIt = fileCaches.find(entityId);
            if (cacheIt == fileCaches.end() || !cacheIt->second)
                continue;

            bool any = false;
            cacheIt->second->forEachSavedCoord([&](const terrain::TileCoord& coord)
            {
                if (grid->hasTile(coord))
                    return;
                plantFiles[entityId].clearUnloaded(kind, coord);
                any = true;
            });
            if (any)
                markUnsaved(entityId);
        }
    }

    void TerrainService::throwWhileLocked() const
    {
        if (isSaveLocked())
            throw std::runtime_error("The terrain cannot be changed while a terrain save or load runs");
        if (isAuthoringLocked())
            throw std::runtime_error("The terrain cannot be changed in Play");
    }

    bool TerrainService::saveVegetation(const SaveInput& input, const std::string& terrainPath,
                                        TerrainPlantFiles::SaveResult& tiles)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false;

        const std::string vegDir = TerrainPlantFiles::directory(PlantKind::Vegetation, terrainPath);
        tiles = input.plants->save(PlantKind::Vegetation, input.grid->getAllTiles(), terrainPath);
        bool anyData = tiles.wroteAny;
        bool allSaved = tiles.saved;

        // Save billboard palette alongside instance data
        if (input.billboardPalette)
        {
            const std::string palettePath = vegDir + "/billboard_palette.vfBillboard";
            anyData = anyData || !input.billboardPalette->empty();
            if (input.billboardPalette->empty())
            {
                if (!input.plants->removePalette(palettePath))
                    allSaved = false;
            }
            else if (vegetation::VegetationSerializer::saveBillboardPalette(palettePath, *input.billboardPalette))
                tiles.palettes.push_back(palettePath);
            else
                allSaved = false;
        }

        if (anyData && allSaved)
            vfLogInfo("TerrainService: Saved vegetation data to {}", vegDir);

        return allSaved;
    }

    bool TerrainService::loadVegetation(uint64_t terrainEntityId, const std::string& terrainPath)
    {
        if (!terrainGrids.contains(terrainEntityId))
            return false;

        const std::string vegDir = TerrainPlantFiles::directory(PlantKind::Vegetation, terrainPath);
        const uint32_t loadedCount = loadTilePlants(PlantKind::Vegetation, terrainEntityId);

        // Load billboard palette
        std::string palettePath = vegDir + "/billboard_palette.vfBillboard";
        if (resource::VirtualFileSystem::instance().exists(palettePath))
        {
            std::vector<vegetation::BillboardPaletteEntry> palette;
            if (vegetation::VegetationSerializer::loadBillboardPalette(palettePath, palette))
            {
                // Store on a GrassComponent so the renderer can find it
                auto& registry = scene::EntityRegistry::getRegistry();
                entt::entity terrainEntity = internal::fromHandle(EntityHandle{terrainEntityId});
                if (registry.valid(terrainEntity))
                {
                    if (!registry.all_of<components::GrassComponent>(terrainEntity))
                        registry.emplace<components::GrassComponent>(terrainEntity);
                    auto& grass = registry.get<components::GrassComponent>(terrainEntity);
                    if (scene::EntityRegistry::isSceneTransitioning())
                        grass.billboardPalette = palette; // SceneLoadedNotification counts the whole scene
                    else
                        resource::editEntityAssets(scene::Entity(terrainEntity),
                                                   resource::AssetLifecycleManager::instance(),
                                                   [&] { grass.billboardPalette = palette; });
                    vfLogInfo("TerrainService: Loaded billboard palette ({} entries)", palette.size());
                }
            }
            else
            {
                plantFiles[terrainEntityId].paletteUnreadable(palettePath);
            }
        }

        if (loadedCount > 0)
        {
            vfLogInfo("TerrainService: Loaded billboard instances ({} tiles) from {}",
                      loadedCount, vegDir);
        }

        return true;
    }

    bool TerrainService::saveFoliage(const SaveInput& input, const std::string& terrainPath,
                                     TerrainPlantFiles::SaveResult& tiles)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false;

        namespace fs = std::filesystem;
        const std::string foliageDir = TerrainPlantFiles::directory(PlantKind::Foliage, terrainPath);
        tiles = input.plants->save(PlantKind::Foliage, input.grid->getAllTiles(), terrainPath);
        bool anyData = tiles.wroteAny;
        bool allSaved = tiles.saved;

        // Save the foliage palette (lives on TerrainService, not on a component).
        const std::string palettePath = foliageDir + "/foliage_palette.json";
        anyData = anyData || !input.foliagePalette.empty();
        if (input.foliagePalette.empty())
        {
            if (!input.plants->removePalette(palettePath))
                allSaved = false;
        }
        else if (foliage::FoliageSerializer::saveFoliagePalette(palettePath, input.foliagePalette))
            tiles.palettes.push_back(palettePath);
        else
            allSaved = false;

        // Save the procedural foliage scatter profile (VK-1585) as a sidecar alongside the palette.
        const std::string scatterPath = foliageDir + "/foliage_scatter.json";
        if (input.foliageScatterProfile.rules.empty() && input.foliageScatterProfile.biomes.empty())
        {
            if (!input.plants->removePalette(scatterPath))
                allSaved = false;
        }
        else
        {
            std::error_code ec;
            fs::create_directories(foliageDir, ec);
            anyData = true;
            if (vegetation::saveScatterProfileFile(scatterPath, input.foliageScatterProfile))
                tiles.palettes.push_back(scatterPath);
            else
                allSaved = false;
        }

        if (anyData && allSaved)
            vfLogInfo("TerrainService: Saved foliage data to {}", foliageDir);

        return allSaved;
    }

    bool TerrainService::loadFoliage(uint64_t terrainEntityId, const std::string& terrainPath)
    {
        if (!terrainGrids.contains(terrainEntityId))
            return false;

        const std::string foliageDir = TerrainPlantFiles::directory(PlantKind::Foliage, terrainPath);
        const uint32_t loadedCount = loadTilePlants(PlantKind::Foliage, terrainEntityId);

        // The whole scene has one palette and one scatter profile. The files are read all the same, or a save would
        // take one that cannot be read for an old one and remove it. An empty one in memory keeps nothing: when the
        // user emptied it, every terrain is unsaved, and none of them comes from its file here.
        const bool keepPalettes = foliagePaletteTakenBack && scene::EntityRegistry::isSceneTransitioning();

        // Load the foliage palette onto TerrainService (drives the render collector).
        std::string palettePath = foliageDir + "/foliage_palette.json";
        if (resource::VirtualFileSystem::instance().exists(palettePath))
        {
            std::vector<foliage::FoliageType> palette;
            if (!foliage::FoliageSerializer::loadFoliagePalette(palettePath, palette))
            {
                plantFiles[terrainEntityId].paletteUnreadable(palettePath);
            }
            else if (!keepPalettes || foliagePalette.empty())
            {
                setFoliagePalette(std::move(palette));
                vfLogInfo("TerrainService: Loaded foliage palette ({} entries)", foliagePalette.size());
            }
        }

        // Load the procedural foliage scatter profile (VK-1585).
        std::string scatterPath = foliageDir + "/foliage_scatter.json";
        if (resource::VirtualFileSystem::instance().exists(scatterPath))
        {
            vegetation::ScatterProfile profile;
            if (!vegetation::loadScatterProfileFile(scatterPath, profile))
                plantFiles[terrainEntityId].paletteUnreadable(scatterPath);
            else if (!keepPalettes || (foliageScatterProfile.rules.empty() && foliageScatterProfile.biomes.empty()))
                setFoliageScatterProfile(std::move(profile));
        }

        if (loadedCount > 0)
        {
            vfLogInfo("TerrainService: Loaded foliage instances ({} tiles) from {}",
                      loadedCount, foliageDir);
        }

        return true;
    }
}
