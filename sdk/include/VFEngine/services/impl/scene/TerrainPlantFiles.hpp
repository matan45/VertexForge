#pragma once
#include "terrain/TerrainTypes.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace terrain
{
    class TerrainFileCache;
    class TerrainTile;
    struct TileIndexEntry;
}

namespace services
{
    enum class PlantKind : uint8_t
    {
        Vegetation, // billboards: <terrain>_vegetation/tile_x_z.vfVegInstances
        Foliage     // meshes: <terrain>_foliage/tile_x_z.vfFoliage
    };

    // The vegetation and foliage files of one terrain. It knows the tiles whose plants are NOT in memory although a file
    // may hold them: the file could not be read, or a save brought the tile in without them. Such a tile looks like one
    // whose plants were erased, and a save would remove its files.
    // The main thread changes it, and so does the terrain tick on the render thread while the main thread waits. Neither
    // does while save() reads it on the thread of the save.
    class TerrainPlantFiles
    {
    public:
        struct SaveResult
        {
            bool saved = true;
            bool wroteAny = false;
            std::vector<terrain::TileCoord> unwritten; // their plants are in memory only
            std::vector<terrain::TileCoord> onDisk;    // their plants are not in memory, but beside the saved terrain
            std::vector<terrain::TileCoord> cleared;   // the files now say what clearUnloaded() asked for
            std::vector<std::string> palettes;         // and profiles: the files that were written
        };

        static std::string directory(PlantKind kind, const std::string& terrainPath);

        // For a tile that comes from the terrain's file. False: its plant file cannot be read, which is logged once.
        bool read(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache);

        // For a tile that is in memory already: reads its plants when they are not. False when that fails.
        bool readIfMissing(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache);

        // The same before an edit, and a failure is logged once: the edit must leave the tile alone, or a save would
        // replace plants that nobody has seen.
        bool readForEdit(PlantKind kind, terrain::TerrainTile& tile, terrain::TerrainFileCache& cache);

        // An edit gave the tile all of its plants, so the file no longer matters.
        void replaced(PlantKind kind, const terrain::TileCoord& coord);

        // A save brought the tile into memory without its plants. take...() returns these tiles once.
        void broughtInForSave(const terrain::TileCoord& coord, const terrain::TerrainFileCache& cache);
        std::vector<terrain::TileCoord> takeTilesBroughtInForSave();

        // Erases the plants of a tile that is not in memory. Until a save its file still has them, but nobody sees them.
        void clearUnloaded(PlantKind kind, const terrain::TileCoord& coord);

        void tileUnloaded(const terrain::TileCoord& coord, const terrain::TerrainFileCache& cache);
        void tileAddedOrRemoved(const terrain::TileCoord& coord);

        // A palette or profile beside the tile files. An empty one has no file, so a save removes the old one. That must
        // not hit a file which could not be read: then the empty palette in memory says nothing about it. It is an
        // ordinary file again once a save has replaced it.
        void paletteUnreadable(const std::string& path) { unreadablePalettes.push_back(path); }
        [[nodiscard]] bool removePalette(const std::string& path) const;

        // Writes the files beside `terrainPath` and removes those of tiles without plants. The file of a tile whose
        // plants are not in memory stays as it is, or is copied when the terrain goes to another path.
        SaveResult save(PlantKind kind, const std::vector<const terrain::TerrainTile*>& tiles,
                        const std::string& terrainPath) const;
        void applySave(PlantKind kind, const SaveResult& result, const std::string& terrainPath);

        // After a save of the whole terrain: `written` are all of its tiles. The files of any other tile would give a
        // tile that is added there later the plants of the old one. A failure is only logged.
        static void removeFilesOfOtherTiles(PlantKind kind, const std::string& terrainPath,
                                            const std::vector<terrain::TileIndexEntry>& written);

    private:
        struct MissingPlants
        {
            std::string path; // beside the terrain, or beside the old one when a save to a new path could not copy it
            std::optional<std::filesystem::file_time_type> damagedSince; // not read again until the file changes
            bool failureLogged = false;
            bool refusalLogged = false;
        };
        using MissingTiles = std::unordered_map<terrain::TileCoord, MissingPlants, terrain::TileCoordHash>;

        MissingTiles& missingOf(PlantKind kind) { return kind == PlantKind::Vegetation ? vegetation : foliage; }
        const MissingTiles& missingOf(PlantKind kind) const
        {
            return kind == PlantKind::Vegetation ? vegetation : foliage;
        }

        using ClearedTiles = std::unordered_set<terrain::TileCoord, terrain::TileCoordHash>;
        ClearedTiles& clearedOf(PlantKind kind)
        {
            return kind == PlantKind::Vegetation ? clearedVegetation : clearedFoliage;
        }
        const ClearedTiles& clearedOf(PlantKind kind) const
        {
            return kind == PlantKind::Vegetation ? clearedVegetation : clearedFoliage;
        }

        MissingTiles vegetation;
        MissingTiles foliage;
        ClearedTiles clearedVegetation;
        ClearedTiles clearedFoliage;
        std::vector<std::string> unreadablePalettes;
        std::vector<terrain::TileCoord> tilesBroughtInForSave;
    };
}
