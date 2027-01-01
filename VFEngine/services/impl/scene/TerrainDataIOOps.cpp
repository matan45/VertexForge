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

        if (!materialPath.empty())
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});
            if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
            {
                registry.get<components::TerrainComponent>(ent).terrainMaterialRef = asset::AssetRef::fromPath(materialPath);
                syncWeightMapLayerCount(terrainEntityId, materialPath);
            }
        }

        auto allTiles = gridIt->second->getAllTiles();
        uint32_t loadedCount = 0;

        for (auto* tile : allTiles)
        {
            auto it = loadedWeights.find(tile->coord);
            if (it != loadedWeights.end())
            {
                if (it->second.resolution == tile->config.getVertexCount())
                {
                    tile->weightMap = std::move(it->second);
                    tile->weightMapDirty = true;
                    tile->weightMapGPUDirty = true;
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

        vfLogInfo("TerrainService: Loaded weight maps for {} of {} tiles", loadedCount, allTiles.size());
        return true;
    }

    TerrainPlantFiles::SaveResult TerrainService::saveTilePlants(PlantKind kind, uint64_t terrainEntityId,
                                                                 const std::string& terrainPath) const
    {
        static const TerrainPlantFiles nothingMissing;
        const auto plantsIt = plantFiles.find(terrainEntityId);
        const TerrainPlantFiles& plants = plantsIt != plantFiles.end() ? plantsIt->second : nothingMissing;
        return plants.save(kind, terrainGrids.at(terrainEntityId)->getAllTiles(), terrainPath);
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
        if (saveInProgress.load(std::memory_order_acquire))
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

        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});
        if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
            registry.get<components::TerrainComponent>(ent).saveDirty = true;
    }

    void TerrainService::throwWhileSaving() const
    {
        if (isSaveLocked())
            throw std::runtime_error("The terrain cannot be changed while a terrain save or load runs");
    }

    bool TerrainService::saveVegetation(uint64_t terrainEntityId, const std::string& terrainPath,
                                        TerrainPlantFiles::SaveResult& tiles) const
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode() || !terrainGrids.contains(terrainEntityId))
            return false;

        const std::string vegDir = TerrainPlantFiles::directory(PlantKind::Vegetation, terrainPath);
        tiles = saveTilePlants(PlantKind::Vegetation, terrainEntityId, terrainPath);
        bool anyData = tiles.wroteAny;
        bool allSaved = tiles.saved;

        // Save billboard palette alongside instance data
        std::vector<vegetation::BillboardPaletteEntry> palette;
        try {
            palette = events::EventDispatcher::instance().query(events::vegetation::GetBillboardPaletteQuery{});
        } catch (...) {}
        if (!palette.empty())
        {
            anyData = true;
            if (!vegetation::VegetationSerializer::saveBillboardPalette(vegDir + "/billboard_palette.vfBillboard", palette))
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
        }

        if (loadedCount > 0)
        {
            vfLogInfo("TerrainService: Loaded billboard instances ({} tiles) from {}",
                      loadedCount, vegDir);
        }

        return true;
    }

    bool TerrainService::saveFoliage(uint64_t terrainEntityId, const std::string& terrainPath,
                                     TerrainPlantFiles::SaveResult& tiles) const
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode() || !terrainGrids.contains(terrainEntityId))
            return false;

        namespace fs = std::filesystem;
        const std::string foliageDir = TerrainPlantFiles::directory(PlantKind::Foliage, terrainPath);
        tiles = saveTilePlants(PlantKind::Foliage, terrainEntityId, terrainPath);
        bool anyData = tiles.wroteAny;
        bool allSaved = tiles.saved;

        // Save the foliage palette (lives on TerrainService, not on a component).
        if (!foliagePalette.empty())
        {
            anyData = true;
            if (!foliage::FoliageSerializer::saveFoliagePalette(foliageDir + "/foliage_palette.json", foliagePalette))
                allSaved = false;
        }

        // Save the procedural foliage scatter profile (VK-1585) as a sidecar alongside the palette.
        if (!foliageScatterProfile.rules.empty())
        {
            std::error_code ec;
            fs::create_directories(foliageDir, ec);
            anyData = true;
            if (!vegetation::saveScatterProfileFile(foliageDir + "/foliage_scatter.json", foliageScatterProfile))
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

        // Load the foliage palette onto TerrainService (drives the render collector).
        std::string palettePath = foliageDir + "/foliage_palette.json";
        if (resource::VirtualFileSystem::instance().exists(palettePath))
        {
            std::vector<foliage::FoliageType> palette;
            if (foliage::FoliageSerializer::loadFoliagePalette(palettePath, palette))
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
            if (vegetation::loadScatterProfileFile(scatterPath, profile))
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
