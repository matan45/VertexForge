#include "TerrainPlantFiles.hpp"

#include "foliage/FoliageSerializer.hpp"
#include "print/Log.hpp"
#include "resource/AtomicFileWriter.hpp"
#include "resource/VFSHelpers.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "terrain/TerrainFileCache.hpp"
#include "terrain/TerrainTile.hpp"
#include "vegetation/VegetationSerializer.hpp"

#include <exception>
#include <format>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace services
{
    namespace
    {
        constexpr PlantKind allKinds[] = {PlantKind::Vegetation, PlantKind::Foliage};

        const char* nameOf(PlantKind kind)
        {
            return kind == PlantKind::Vegetation ? "vegetation" : "foliage";
        }

        std::string tilePath(PlantKind kind, const std::string& terrainPath, const terrain::TileCoord& coord)
        {
            return std::format("{}/tile_{}_{}{}", TerrainPlantFiles::directory(kind, terrainPath), coord.x, coord.z,
                               kind == PlantKind::Vegetation ? ".vfVegInstances" : ".vfFoliage");
        }

        bool loadTile(PlantKind kind, const std::string& path, terrain::TerrainTile& tile)
        {
            if (kind == PlantKind::Vegetation)
            {
                std::vector<vegetation::BillboardInstance> instances;
                if (!vegetation::VegetationSerializer::loadBillboardInstances(path, instances))
                    return false;
                tile.billboardInstances = std::move(instances);
                tile.billboardInstancesDirty = true;
                tile.billboardInstancesGPUDirty = true;
                return true;
            }

            std::vector<foliage::FoliageInstance> instances;
            if (!foliage::FoliageSerializer::loadFoliageInstances(path, instances))
                return false;
            tile.foliageInstances = std::move(instances);
            tile.foliageInstancesDirty = true;
            tile.foliageInstancesGPUDirty = true;
            return true;
        }

        // Also true when the tile has no file. Runs in the frame, so nothing may throw out of it.
        bool loadTileIfSaved(PlantKind kind, const std::string& path, terrain::TerrainTile& tile)
        {
            try
            {
                return !resource::VirtualFileSystem::instance().exists(path) || loadTile(kind, path, tile);
            }
            catch (const std::exception&)
            {
                return false;
            }
        }

        bool removeFile(const std::string& path)
        {
            std::error_code ec;
            std::filesystem::remove(path, ec); // no error when there is none
            if (ec)
                vfLogError("TerrainService: Could not remove '{}': {}", path, ec.message());
            return !ec;
        }

        // Memory holds all plants of the tile. Without any, its old file would bring the erased ones back.
        bool writeTile(PlantKind kind, const std::string& path, const terrain::TerrainTile& tile)
        {
            if (kind == PlantKind::Vegetation)
                return tile.billboardInstances.empty()
                           ? removeFile(path)
                           : vegetation::VegetationSerializer::saveBillboardInstances(path, tile.billboardInstances);
            return tile.foliageInstances.empty()
                       ? removeFile(path)
                       : foliage::FoliageSerializer::saveFoliageInstances(path, tile.foliageInstances);
        }

        bool copyTileFile(const std::string& source, const std::string& target)
        {
            std::error_code ec;
            if (!std::filesystem::exists(source, ec) && !ec)
                return removeFile(target); // the tile has no plants

            std::string error = "it cannot be read";
            const auto size = std::filesystem::file_size(source, ec);
            const std::vector<uint8_t> bytes = resource::readFileBytes(source);
            if (!ec && bytes.size() == size)
            {
                std::filesystem::create_directories(std::filesystem::path(target).parent_path(), ec);
                if (resource::writeFileAtomically(
                        target, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), error))
                    return true;
            }
            vfLogError("TerrainService: Could not copy '{}' to '{}': {}", source, target, error);
            return false;
        }

        bool isSameFile(const std::string& a, const std::string& b)
        {
            std::error_code ec;
            return a == b || std::filesystem::equivalent(a, b, ec);
        }
    }

    std::string TerrainPlantFiles::directory(PlantKind kind, const std::string& terrainPath)
    {
        const std::filesystem::path path(terrainPath);
        return (path.parent_path() / (path.stem().string() + "_" + nameOf(kind))).lexically_normal().string();
    }

    bool TerrainPlantFiles::read(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache)
    {
        MissingTiles& missing = missingOf(kind);
        const auto known = missing.find(tile.coord);
        const std::string defaultPath = tilePath(kind, cache.getFilePath(), tile.coord);
        const std::string path = known != missing.end() ? known->second.path : defaultPath;

        std::error_code ec;
        const auto writeTime = std::filesystem::last_write_time(path, ec);
        if (!ec && known != missing.end() && known->second.damagedSince == writeTime)
            return false;

        // While this is open no other program can lock the file, so a read that fails means damaged bytes.
        const std::ifstream open(path);
        if (loadTileIfSaved(kind, path, tile))
        {
            if (known != missing.end())
                missing.erase(known);
            if (path != defaultPath)
                cache.markPlantsDirty(tile.coord); // no file beside this terrain holds them yet
            return true;
        }

        MissingPlants& entry = missing[tile.coord];
        entry.path = path;
        if (open.is_open() && !ec)
            entry.damagedSince = writeTime;
        if (!std::exchange(entry.failureLogged, true))
        {
            vfLogError("TerrainService: Could not read '{}', so tile ({}, {}) shows no {}. A save keeps the file.", path,
                       tile.coord.x, tile.coord.z, nameOf(kind));
        }
        return false;
    }

    bool TerrainPlantFiles::readIfMissing(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache)
    {
        return !missingOf(kind).contains(tile.coord) || read(kind, tile, cache);
    }

    bool TerrainPlantFiles::readForEdit(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache)
    {
        if (readIfMissing(kind, tile, cache))
            return true;

        MissingPlants& entry = missingOf(kind).at(tile.coord);
        if (!std::exchange(entry.refusalLogged, true))
        {
            vfLogError("TerrainService: The {} of tile ({}, {}) cannot be changed, because '{}' cannot be read. Repair "
                       "the file or remove it.",
                       nameOf(kind), tile.coord.x, tile.coord.z, entry.path);
        }
        return false;
    }

    void TerrainPlantFiles::replaced(PlantKind kind, const terrain::TileCoord& coord)
    {
        missingOf(kind).erase(coord);
    }

    void TerrainPlantFiles::broughtInForSave(const terrain::TileCoord& coord, const terrain::TerrainFileCache& cache)
    {
        for (const PlantKind kind : allKinds)
            missingOf(kind).try_emplace(coord, MissingPlants{.path = tilePath(kind, cache.getFilePath(), coord)});
        tilesBroughtInForSave.push_back(coord);
    }

    std::vector<terrain::TileCoord> TerrainPlantFiles::takeTilesBroughtInForSave()
    {
        return std::exchange(tilesBroughtInForSave, {});
    }

    void TerrainPlantFiles::tileUnloaded(const terrain::TileCoord& coord, const terrain::TerrainFileCache& cache)
    {
        // read() looks beside the terrain by itself when the tile comes back.
        for (const PlantKind kind : allKinds)
        {
            MissingTiles& missing = missingOf(kind);
            if (const auto known = missing.find(coord);
                known != missing.end() && known->second.path == tilePath(kind, cache.getFilePath(), coord))
                missing.erase(known);
        }
    }

    void TerrainPlantFiles::tileAddedOrRemoved(const terrain::TileCoord& coord)
    {
        for (const PlantKind kind : allKinds)
            missingOf(kind).erase(coord);
        std::erase(tilesBroughtInForSave, coord);
    }

    TerrainPlantFiles::SaveResult TerrainPlantFiles::save(PlantKind kind,
                                                          const std::vector<terrain::TerrainTile*>& tiles,
                                                          const std::string& terrainPath) const
    {
        SaveResult result;
        const MissingTiles& missing = missingOf(kind);

        // Also of tiles that are not loaded: an earlier save to this path may have left their files elsewhere.
        for (const auto& [coord, plants] : missing)
        {
            const std::string target = tilePath(kind, terrainPath, coord);
            if (isSameFile(plants.path, target) || copyTileFile(plants.path, target))
                result.onDisk.push_back(coord);
            else
                result.saved = false;
        }

        for (const terrain::TerrainTile* tile : tiles)
        {
            if (!tile || missing.contains(tile->coord))
                continue;
            if (kind == PlantKind::Vegetation ? tile->hasBillboardInstances() : tile->hasFoliageInstances())
                result.wroteAny = true;
            if (!writeTile(kind, tilePath(kind, terrainPath, tile->coord), *tile))
            {
                vfLogError("TerrainService: Failed to save the {} of tile ({}, {})", nameOf(kind), tile->coord.x,
                           tile->coord.z);
                result.unwritten.push_back(tile->coord);
                result.saved = false;
            }
        }
        return result;
    }

    void TerrainPlantFiles::applySave(PlantKind kind, const SaveResult& result, const std::string& terrainPath)
    {
        MissingTiles& missing = missingOf(kind);
        for (const terrain::TileCoord& coord : result.onDisk)
        {
            if (const auto known = missing.find(coord); known != missing.end())
            {
                known->second.path = tilePath(kind, terrainPath, coord);
                known->second.damagedSince.reset();
            }
        }
    }
}
