#pragma once
#include "TerrainExport.hpp"

#include "TerrainSerializer.hpp"
#include "TerrainTileGenerator.hpp"
#include <chrono>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace terrain
{
#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_TERRAIN_API TerrainFileCache
    {
    private:
        std::string filePath;
        TerrainFileHeader header;
        std::unordered_map<TileCoord, TileIndexEntry, TileCoordHash> indexMap;
        std::unordered_set<TileCoord, TileCoordHash> dirtyCoords;
        std::unordered_set<TileCoord, TileCoordHash> dirtyPlantCoords;
        uint64_t indexTableOffset = 0;
        uint64_t relocationEpoch = 0; // the index is good for as long as terrainFileRelocationEpoch() is this
        bool tilesAddedOrRemoved = false;
        bool wholeSavePrepared = false;
        std::chrono::steady_clock::time_point nextPoll{};
        size_t currentRAMUsage = 0;
    public:
        // Precondition: TerrainSerializer::recoverPending() has already run for this path. The
        // header and index passed in are snapshots, and an unsettled save journal would make them
        // describe a generation that is about to change underneath the cache.
        explicit TerrainFileCache(const std::string& filePath,
                         const TerrainFileHeader& header,
                         const std::vector<TileIndexEntry>& index,
                         uint64_t indexTableOffset = 0);
        ~TerrainFileCache() = default;

        bool ensureLODsLoaded(TerrainTile& tile, TerrainTileGenerator& generator,
                              const TileLookup& getTile = nullptr);

        bool ensureHeightsLoaded(TerrainTile& tile);
        bool ensureCaveDataLoaded(TerrainTile& tile);

        void evictTileGeometry(TerrainTile& tile);

        void markDirty(const TileCoord& coord);

        // For vegetation and foliage, which lie in their own files: only isTileDirty() knows these tiles, so an
        // incremental save does not write their heights again.
        void markPlantsDirty(const TileCoord& coord);
        void clearDirtyPlants();

        void addNewTileEntry(const TileCoord& coord);
        void removeEntry(const TileCoord& coord);

        // Takes the index of the file that a save has just written. No tile is dirty then.
        void adoptIndex(const std::string& newPath, const TerrainFileIndex& written);
        // The same, but from the file. It can fail, and the cache stays as it was then.
        bool refreshIndex(const std::string& newPath);

        // Catches up with a file that something else has written since, such as the renaming of a terrain material, which
        // moves every tile. Unsaved, new and removed tiles stay what they are. False when the file cannot be read.
        // Main thread only, like everything here that changes the index.
        bool followFile();
        // The same, but only when a terrain file was moved around since. Needed before the index is used to read a tile:
        // at an old place there are the bytes of something else.
        bool ensureIndexCurrent();
        [[nodiscard]] bool isIndexCurrent() const;
        // The same for the renderer, which asks in every frame: a file that cannot be read is left alone for a while.
        bool pollIndexCurrent();

        // The worker of a save cannot see that the main thread has prepared the whole terrain and not only the dirty tiles.
        void setWholeSavePrepared(bool prepared) { wholeSavePrepared = prepared; }
        [[nodiscard]] bool isWholeSavePrepared() const { return wholeSavePrepared; }

        [[nodiscard]] bool hasMeshletCache() const;
        [[nodiscard]] const std::string& getFilePath() const { return filePath; }

        [[nodiscard]] std::vector<TileCoord> getAvailableCoords() const;
        [[nodiscard]] std::vector<TileCoord> getSavedCoords() const;
        [[nodiscard]] bool hasCoord(const TileCoord& coord) const;
        // True when unloading the tile would lose changes.
        [[nodiscard]] bool isTileDirty(const TileCoord& coord) const;

        [[nodiscard]] const std::unordered_set<TileCoord, TileCoordHash>& getDirtyCoords() const;
        [[nodiscard]] size_t getDirtyCount() const;
        [[nodiscard]] uint64_t getIndexTableOffset() const { return indexTableOffset; }
        [[nodiscard]] const TerrainFileHeader& getHeader() const { return header; }
        [[nodiscard]] const std::unordered_map<TileCoord, TileIndexEntry, TileCoordHash>& getIndexMap() const;
        [[nodiscard]] bool hasNewOrRemovedTiles() const;
        void clearDirtyCoords();

        template<typename F>
        void forEachSavedCoord(F&& func) const
        {
            for (const auto& [coord, entry] : indexMap)
            {
                if (entry.heightDataOffset != 0)
                    func(coord);
            }
        }

    private:

        [[nodiscard]] const TileIndexEntry* findIndex(const TileCoord& coord) const;
        [[nodiscard]] size_t estimateTileRAMUsage(const TerrainTile& tile) const;
    };
#pragma warning(pop)

} // namespace terrain
