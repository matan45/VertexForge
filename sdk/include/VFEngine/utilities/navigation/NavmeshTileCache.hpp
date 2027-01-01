#pragma once
#include "NavmeshData.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace navigation
{
    // Utilities-local mirror of events::navmesh::NavmeshStreamingConfig plus the
    // on/off flag — persisted in index.vfNavIndex so streaming is an asset-level
    // opt-in (terrain parity). Defaults keep streaming OFF (eager full load).
    struct NavmeshIndexStreamingSettings
    {
        uint8_t enabled = 0;
        float loadRadius = 512.0f;
        float unloadRadius = 640.0f;
        int32_t maxLoadsPerFrame = 2;
        int32_t maxUnloadsPerFrame = 2;
        float lodDistances[3] = {256.0f, 512.0f, 1024.0f};
    };

    struct NavmeshTileIndex
    {
        uint32_t magic = NAVMESH_FILE_MAGIC;
        uint32_t version = NAVMESH_TILE_FILE_VERSION;
        types::NavmeshBakeSettings settings;
        glm::vec3 boundsMin{0.0f};
        glm::vec3 boundsMax{0.0f};
        NavmeshIndexStreamingSettings streaming;
        // Which files belong to this index: 0 = the tiles beside it (every navmesh before version 7), 1 or 2 = those in
        // the folder tiles_1 or tiles_2. A whole new navmesh is written to a free set, so the swap of this one file
        // replaces the old one. The cache sets it.
        uint8_t tileSet = 0;
        std::vector<NavmeshTileCoord> tileCoords;
        // The drop links that the bake found. They are in their tiles too, but Detour leaves out a link that starts above
        // or below all ground of its tile, so a tile that is built again gets them from here. Empty before version 7.
        std::vector<NavmeshOffMeshConnection> generatedLinks;
    };

    class NavmeshTileCache
    {
    public:
        // Reads route through these so tiles resolve from the .vfpak in shipped
        // builds (default: VirtualFileSystem) and tests can inject in-memory data.
        // Writes always target the real filesystem (editor-only) and are rejected
        // in archive mode.
        using FileReadFn = std::function<std::vector<uint8_t>(const std::string&)>;
        using FileExistsFn = std::function<bool(const std::string&)>;

        explicit NavmeshTileCache(const std::string& directory);
        // Deletes the files of a staged set that was not committed.
        ~NavmeshTileCache();
        NavmeshTileCache(const NavmeshTileCache&) = delete;
        NavmeshTileCache& operator=(const NavmeshTileCache&) = delete;

        // An empty tile set beside the one that the folder's index names, for a navmesh that replaces it as a whole.
        // nullptr: that index cannot be read, or the set's folder cannot be emptied (logged).
        [[nodiscard]] static std::unique_ptr<NavmeshTileCache> createStaged(const std::string& directory);
        // Makes the staged set the navmesh of the folder, with the settings of `index`, and deletes the tiles of the old
        // one. False: the old one is as it was.
        [[nodiscard]] bool commit(NavmeshTileIndex index);

        void setFileAccess(FileReadFn read, FileExistsFn exists);

        // Non-LOD methods (default to LOD 0)
        bool saveTile(const NavmeshTileCoord& coord, const NavmeshTileData& data);
        bool loadTile(const NavmeshTileCoord& coord, NavmeshTileData& outData);
        bool hasTile(const NavmeshTileCoord& coord) const;
        // Whether the file is there. hasTile() answers from the index.
        [[nodiscard]] bool hasTileFile(const NavmeshTileCoord& coord) const;
        // Its files are deleted when saveIndexIfChanged() has written an index without it.
        void removeTile(const NavmeshTileCoord& coord);

        // LOD-aware overloads. A coarse tile that could not be loaded is not looked for again until it is saved:
        // streaming asks in every frame.
        bool saveTile(const NavmeshTileLodKey& key, const NavmeshTileData& data);
        bool loadTile(const NavmeshTileLodKey& key, NavmeshTileData& outData);
        bool hasTile(const NavmeshTileLodKey& key) const;

        bool saveIndex(const NavmeshTileIndex& index);
        bool loadIndex(NavmeshTileIndex& outIndex);
        // Writes the index again when a tile was added or removed: a load brings back only the tiles that it lists.
        void saveIndexIfChanged();
        // Writes the index with these streaming settings and the tiles as they are now. False: not written (logged).
        [[nodiscard]] bool saveStreaming(const NavmeshIndexStreamingSettings& streaming);

        void forEachTile(const std::function<void(const NavmeshTileCoord&)>& callback) const;
        [[nodiscard]] size_t getTileCount() const { return knownTiles.size(); }

        [[nodiscard]] const std::string& getDirectory() const { return directory; }

    private:
        static constexpr std::chrono::seconds INDEX_RETRY_DELAY{5};

        std::string directory;
        FileReadFn readFileFn;
        FileExistsFn fileExistsFn;
        std::unordered_set<NavmeshTileCoord, NavmeshTileCoordHash> knownTiles;
        std::unordered_set<NavmeshTileLodKey, NavmeshTileLodKeyHash> knownTileLods;
        std::unordered_set<NavmeshTileLodKey, NavmeshTileLodKeyHash> missingTileLods;

        uint8_t tileSet = 0;
        bool staged = false;
        std::optional<NavmeshTileIndex> savedIndex; // as last read or written
        bool indexChanged = false;
        std::chrono::steady_clock::time_point indexRetryAt{};
        std::vector<NavmeshTileCoord> removedTiles; // their files go after the index

        [[nodiscard]] std::string getTileFolder(uint8_t set) const;
        [[nodiscard]] std::string getTilePath(const NavmeshTileCoord& coord) const;
        [[nodiscard]] std::string getTilePath(const NavmeshTileLodKey& key) const;
        [[nodiscard]] std::string getIndexPath() const;
        void removeLodFiles(const NavmeshTileCoord& coord);
        // Lists the tiles of this cache in the index and saves it.
        bool saveIndexOfKnownTiles(NavmeshTileIndex index);
    };
}
