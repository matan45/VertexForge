#include "TerrainFileCache.hpp"
#include "TerrainFileAccess.hpp"
#include "../print/Log.hpp"
#include "TerrainTile.hpp"
#include "../resource/Types.hpp"

namespace terrain
{
    namespace
    {
        bool readIndex(const std::string& path, TerrainFileIndex& outIndex)
        {
            outIndex.relocationEpoch = terrainFileRelocationEpoch(); // before the read, so a rewrite after it is noticed
            return TerrainSerializer::readHeader(path, outIndex.header, outIndex.entries, &outIndex.tableOffset);
        }
    }

    TerrainFileCache::TerrainFileCache(const std::string& filePath,
                                       const TerrainFileHeader& header,
                                       const std::vector<TileIndexEntry>& index,
                                       uint64_t indexTableOffset)
        : filePath(filePath)
        , header(header)
        , indexTableOffset(indexTableOffset)
        , relocationEpoch(terrainFileRelocationEpoch())
    {
        for (const auto& entry : index)
        {
            TileCoord coord{entry.coordX, entry.coordZ};
            indexMap[coord] = entry;
        }
    }

    bool TerrainFileCache::ensureLODsLoaded(TerrainTile& tile, TerrainTileGenerator& generator,
                                             const TileLookup& getTile)
    {
        if (tile.hasAnyLODData())
            return true;
        if (!ensureIndexCurrent())
            return false;

        const TileIndexEntry* entry = findIndex(tile.coord);
        if (!entry)
        {
            vfLogError("TerrainFileCache: No index entry for tile ({}, {})", tile.coord.x, tile.coord.z);
            return false;
        }

        // Dynamically added tile not yet saved to disk
        if (entry->heightDataOffset == 0)
            return false;

        if (hasMeshletCache() && entry->meshletDataOffset != 0)
        {
            std::array<TileLODData, TERRAIN_LOD_COUNT> lodData;
            if (TerrainSerializer::readTileLODData(filePath, *entry, lodData))
            {
                size_t oldUsage = estimateTileRAMUsage(tile);
                tile.lodLevels = std::move(lodData);
                tile.isDirty = false;
                tile.dirtyLODMask = 0;
                // Heights, weights and holes come together, so with the heights in memory the others are there too, and
                // they may hold edits that the file does not.
                const bool hasItsData = tile.hasHeightData();
                if (hasItsData)
                    tile.updateWorldBounds();

                if (entry->weightDataOffset != 0 && !(hasItsData && tile.hasWeightMap()))
                {
                    TileWeightMapData weights;
                    if (TerrainSerializer::readTileWeights(filePath, *entry, weights))
                    {
                        tile.weightMap = std::move(weights);
                        tile.weightMapGPUDirty = true;
                    }
                }

                if (hasItsData)
                {
                    tile.topologyDirty = tile.topologyDirty || tile.hasHoleMask();
                }
                else if (entry->holeMaskDataOffset != 0)
                {
                    std::vector<uint8_t> holeMask;
                    if (TerrainSerializer::readTileHoleMask(filePath, *entry, holeMask))
                    {
                        tile.holeMask = std::move(holeMask);
                        tile.topologyDirty = true;
                    }
                }

                size_t newUsage = estimateTileRAMUsage(tile);
                if (newUsage >= oldUsage)
                    currentRAMUsage += (newUsage - oldUsage);
                else if (currentRAMUsage > (oldUsage - newUsage))
                    currentRAMUsage -= (oldUsage - newUsage);
                else
                    currentRAMUsage = 0;
                return true;
            }

            vfLogWarning("TerrainFileCache: Failed to read LOD cache for tile ({}, {}), falling back to regeneration",
                         tile.coord.x, tile.coord.z);
        }

        if (!ensureHeightsLoaded(tile))
            return false;

        size_t oldUsage = estimateTileRAMUsage(tile);
        generator.generateAllLODs(tile, nullptr, getTile);

        size_t newUsage = estimateTileRAMUsage(tile);
        if (newUsage >= oldUsage)
            currentRAMUsage += (newUsage - oldUsage);
        else if (currentRAMUsage > (oldUsage - newUsage))
            currentRAMUsage -= (oldUsage - newUsage);
        else
            currentRAMUsage = 0;
        return tile.hasAnyLODData();
    }

    bool TerrainFileCache::ensureHeightsLoaded(TerrainTile& tile)
    {
        if (tile.hasHeightData())
            return true;
        if (!ensureIndexCurrent())
            return false;

        const TileIndexEntry* entry = findIndex(tile.coord);
        if (!entry)
        {
            vfLogError("TerrainFileCache: No index entry for tile ({}, {})", tile.coord.x, tile.coord.z);
            return false;
        }

        // Dynamically added tile not yet saved to disk
        if (entry->heightDataOffset == 0)
            return false;

        size_t oldUsage = estimateTileRAMUsage(tile);

        std::vector<float> heights;
        if (!TerrainSerializer::readTileHeights(filePath, *entry, heights))
        {
            vfLogError("TerrainFileCache: Failed to read heights for tile ({}, {})", tile.coord.x, tile.coord.z);
            return false;
        }

        // initializeFromHeights() makes such a tile flat, and the next save would write that over the ground in the file.
        const size_t vertexCount = tile.config.getVertexCount();
        if (!heights.empty() && heights.size() != vertexCount * vertexCount)
        {
            vfLogError("TerrainFileCache: Tile ({}, {}) is damaged in {}: {} heights instead of {}", tile.coord.x,
                       tile.coord.z, filePath, heights.size(), vertexCount * vertexCount);
            return false;
        }
        if (heights.empty())
            vfLogWarning("TerrainFileCache: Tile ({}, {}) has no heights in {}. It is flat now.", tile.coord.x,
                         tile.coord.z, filePath);

        tile.initializeFromHeights(heights);

        if (entry->weightDataOffset != 0)
        {
            TileWeightMapData weights;
            if (TerrainSerializer::readTileWeights(filePath, *entry, weights))
            {
                tile.weightMap = std::move(weights);
                tile.weightMapGPUDirty = true;
            }
        }

        if (entry->holeMaskDataOffset != 0)
        {
            std::vector<uint8_t> holeMask;
            if (TerrainSerializer::readTileHoleMask(filePath, *entry, holeMask))
            {
                tile.holeMask = std::move(holeMask);
                tile.topologyDirty = true;
            }
        }

        if (entry->caveSdfDataOffset != 0)
        {
            auto caveData = std::make_unique<CaveSDFData>();
            if (TerrainSerializer::readTileCaveData(filePath, *entry, *caveData))
            {
                tile.caveData = std::move(caveData);
                tile.caveDirty = true;
                tile.caveGPUDirty = true;
            }
        }

        size_t newUsage = estimateTileRAMUsage(tile);
        if (newUsage >= oldUsage)
            currentRAMUsage += (newUsage - oldUsage);
        else if (currentRAMUsage > (oldUsage - newUsage))
            currentRAMUsage -= (oldUsage - newUsage);
        else
            currentRAMUsage = 0;
        return true;
    }

    bool TerrainFileCache::ensureCaveDataLoaded(TerrainTile& tile)
    {
        if (tile.hasCaveData())
            return true;
        if (!ensureIndexCurrent())
            return false;

        const TileIndexEntry* entry = findIndex(tile.coord);
        if (!entry || entry->caveSdfDataOffset == 0)
            return false;

        auto caveData = std::make_unique<CaveSDFData>();
        if (!TerrainSerializer::readTileCaveData(filePath, *entry, *caveData))
            return false;

        tile.caveData = std::move(caveData);
        tile.caveDirty = true;
        tile.caveGPUDirty = true;
        return true;
    }

    void TerrainFileCache::evictTileGeometry(TerrainTile& tile)
    {
        if (dirtyCoords.count(tile.coord))
            return;

        size_t oldUsage = estimateTileRAMUsage(tile);

        for (auto& lod : tile.lodLevels)
        {
            lod.clear();
            std::vector<resource::Vertex>().swap(lod.vertices);
            std::vector<uint32_t>().swap(lod.indices);
            std::vector<resource::Meshlet>().swap(lod.meshlets);
            std::vector<uint32_t>().swap(lod.meshletVertices);
            std::vector<uint32_t>().swap(lod.meshletPrimitives);
        }

        std::vector<float>().swap(tile.heightData);
        std::vector<uint8_t>().swap(tile.holeMask);
        tile.weightMap = TileWeightMapData{};

        size_t newUsage = estimateTileRAMUsage(tile);
        if (oldUsage > newUsage)
            currentRAMUsage -= (oldUsage - newUsage);
        else
            currentRAMUsage = 0;
    }

    void TerrainFileCache::markDirty(const TileCoord& coord)
    {
        dirtyCoords.insert(coord);
    }

    void TerrainFileCache::markPlantsDirty(const TileCoord& coord)
    {
        dirtyPlantCoords.insert(coord);
    }

    void TerrainFileCache::clearDirtyPlants()
    {
        dirtyPlantCoords.clear();
    }

    void TerrainFileCache::addNewTileEntry(const TileCoord& coord)
    {
        TileIndexEntry entry{};
        entry.coordX = coord.x;
        entry.coordZ = coord.z;
        // Zero offsets indicate no file data yet
        entry.heightDataOffset = 0;
        entry.heightDataSize = 0;
        entry.weightDataOffset = 0;
        entry.meshletDataOffset = 0;
        entry.holeMaskDataOffset = 0;
        indexMap[coord] = entry;
        dirtyCoords.insert(coord);
        tilesAddedOrRemoved = true;
    }

    void TerrainFileCache::removeEntry(const TileCoord& coord)
    {
        indexMap.erase(coord);
        dirtyCoords.erase(coord);
        dirtyPlantCoords.erase(coord);
        removedCoords.insert(coord);
        tilesAddedOrRemoved = true;
    }

    bool TerrainFileCache::refreshIndex(const std::string& newPath)
    {
        TerrainFileIndex onDisk;
        if (!readIndex(newPath, onDisk))
        {
            vfLogError("TerrainFileCache: Failed to refresh index from {}", newPath);
            return false;
        }

        adoptIndex(newPath, onDisk);
        return true;
    }

    void TerrainFileCache::adoptIndex(const std::string& newPath, const TerrainFileIndex& written)
    {
        filePath = newPath;
        header = written.header;
        indexTableOffset = written.tableOffset;
        relocationEpoch = written.relocationEpoch;
        tilesAddedOrRemoved = false;
        removedCoords.clear();

        indexMap.clear();
        for (const auto& entry : written.entries)
            indexMap[TileCoord{entry.coordX, entry.coordZ}] = entry;

        dirtyCoords.clear();
    }

    bool TerrainFileCache::followFile()
    {
        // A commit that was interrupted leaves an index that is only half written.
        TerrainFileIndex onDisk;
        if (TerrainSerializer::recoverPending(filePath) == TerrainRecoveryResult::Failed || !readIndex(filePath, onDisk))
            return false;

        header = onDisk.header;
        indexTableOffset = onDisk.tableOffset;
        relocationEpoch = onDisk.relocationEpoch;

        std::unordered_map<TileCoord, TileIndexEntry, TileCoordHash> inFile;
        for (const auto& entry : onDisk.entries)
            inFile[TileCoord{entry.coordX, entry.coordZ}] = entry;

        std::vector<TileCoord> goneFromFile;
        for (auto& [coord, entry] : indexMap)
        {
            if (entry.heightDataOffset == 0)
                continue; // added since the last save
            if (const auto found = inFile.find(coord); found != inFile.end())
                entry = found->second;
            else
                goneFromFile.push_back(coord);
        }

        // A tile that only the file has came from another program, unless it was removed here.
        for (const auto& [coord, entry] : inFile)
        {
            if (!removedCoords.contains(coord))
                indexMap.try_emplace(coord, entry);
        }
        for (const TileCoord& coord : goneFromFile)
            addNewTileEntry(coord);
        return true;
    }

    bool TerrainFileCache::ensureIndexCurrent()
    {
        return isIndexCurrent() || followFile();
    }

    bool TerrainFileCache::isIndexCurrent() const
    {
        return relocationEpoch == terrainFileRelocationEpoch();
    }

    bool TerrainFileCache::pollIndexCurrent()
    {
        if (isIndexCurrent())
            return true;
        if (std::chrono::steady_clock::now() < nextPoll)
            return false;
        if (followFile())
            return true;
        nextPoll = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        return false;
    }

    std::vector<TileCoord> TerrainFileCache::getAvailableCoords() const
    {
        std::vector<TileCoord> coords;
        coords.reserve(indexMap.size());
        for (const auto& [coord, entry] : indexMap)
        {
            coords.push_back(coord);
        }
        return coords;
    }

    std::vector<TileCoord> TerrainFileCache::getSavedCoords() const
    {
        std::vector<TileCoord> coords;
        coords.reserve(indexMap.size());
        for (const auto& [coord, entry] : indexMap)
        {
            if (entry.heightDataOffset != 0)
                coords.push_back(coord);
        }
        return coords;
    }

    bool TerrainFileCache::hasCoord(const TileCoord& coord) const
    {
        return indexMap.find(coord) != indexMap.end();
    }

    bool TerrainFileCache::isTileDirty(const TileCoord& coord) const
    {
        return dirtyCoords.contains(coord) || dirtyPlantCoords.contains(coord);
    }

    const std::unordered_set<TileCoord, TileCoordHash>& TerrainFileCache::getDirtyCoords() const
    {
        return dirtyCoords;
    }

    size_t TerrainFileCache::getDirtyCount() const
    {
        return dirtyCoords.size();
    }

    const std::unordered_map<TileCoord, TileIndexEntry, TileCoordHash>& TerrainFileCache::getIndexMap() const
    {
        return indexMap;
    }

    bool TerrainFileCache::hasNewOrRemovedTiles() const
    {
        return tilesAddedOrRemoved;
    }

    void TerrainFileCache::clearDirtyCoords()
    {
        dirtyCoords.clear();
    }

    bool TerrainFileCache::hasMeshletCache() const
    {
        return hasFlag(header.flags, TerrainFormatFlags::HAS_MESHLET_CACHE);
    }

    const TileIndexEntry* TerrainFileCache::findIndex(const TileCoord& coord) const
    {
        auto it = indexMap.find(coord);
        if (it == indexMap.end())
            return nullptr;
        return &it->second;
    }

    size_t TerrainFileCache::estimateTileRAMUsage(const TerrainTile& tile) const
    {
        size_t usage = 0;
        usage += tile.heightData.capacity() * sizeof(float);
        usage += tile.holeMask.capacity() * sizeof(uint8_t);

        for (const auto& lod : tile.lodLevels)
        {
            usage += lod.vertices.capacity() * sizeof(resource::Vertex);
            usage += lod.indices.capacity() * sizeof(uint32_t);
            usage += lod.meshlets.capacity() * sizeof(resource::Meshlet);
            usage += lod.meshletVertices.capacity() * sizeof(uint32_t);
            usage += lod.meshletPrimitives.capacity() * sizeof(uint32_t);
        }

        for (const auto& layer : tile.weightMap.layerWeights)
        {
            usage += layer.capacity() * sizeof(float);
        }

        return usage;
    }

} // namespace terrain
