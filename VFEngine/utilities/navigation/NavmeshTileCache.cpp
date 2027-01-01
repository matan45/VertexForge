#include "NavmeshTileCache.hpp"
#include "../print/Log.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../resource/VirtualFileSystem.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <type_traits>

namespace navigation
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr uint8_t LAST_TILE_SET = 2;
        constexpr uint8_t LAST_TILE_LOD = 2; // NavmeshLodConfig: up to 3 levels

        static_assert(sizeof(NavmeshOffMeshConnection) == 36, "its bytes are written to the index: a new version is needed");

        // Sequential reader over a byte buffer (pak entries arrive as whole buffers)
        struct BufferReader
        {
            const std::vector<uint8_t>& buf;
            size_t pos = 0;

            size_t remaining() const { return buf.size() - pos; }

            bool read(void* dst, size_t size)
            {
                if (size > remaining())
                    return false;
                std::memcpy(dst, buf.data() + pos, size);
                pos += size;
                return true;
            }
        };

        template <typename T>
        void append(std::string& bytes, const T& value)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            bytes.append(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        void appendTileData(std::string& bytes, const NavmeshTileData& data)
        {
            append(bytes, data.dataSize);
            if (data.dataSize > 0)
                bytes.append(reinterpret_cast<const char*>(data.data.data()), data.dataSize);
        }

        bool readTileData(BufferReader& reader, NavmeshTileData& outData)
        {
            // A damaged size must not ask for gigabytes.
            if (!reader.read(&outData.dataSize, sizeof(outData.dataSize)) || outData.dataSize > reader.remaining())
                return false;
            outData.data.resize(outData.dataSize);
            return outData.dataSize == 0 || reader.read(outData.data.data(), outData.dataSize);
        }

        // Swaps the file in whole, so a reader never sees half of it and a full disk leaves the old one.
        bool writeFile(const std::string& folder, const std::string& path, const std::string& bytes)
        {
            std::error_code ec;
            fs::create_directories(folder, ec); // when this fails, the write does too and says why
            std::string error;
            if (resource::writeFileAtomically(path, bytes, error))
                return true;
            vfLogError("NavmeshTileCache: '{}' was not written: {}", path, error);
            return false;
        }

        // "tile_3_4.vfNavTile", "tile_3_4_lod1.vfNavTile", and what a crash leaves of a write ("....vfNavTile.tmp").
        bool isTileFile(const fs::path& path)
        {
            const std::wstring name = path.filename().wstring();
            return name.starts_with(L"tile_") && (name.ends_with(L".vfNavTile") ||
                                                  (name.ends_with(L".tmp") && name.find(L".vfNavTile.") != std::wstring::npos));
        }

        // Deletes the tiles in a folder and nothing else: the user chose where the navmesh is saved. False: one is left.
        bool removeTileFiles(const fs::path& folder)
        {
            std::error_code ec;
            if (fs::status(folder, ec).type() == fs::file_type::not_found)
                return true;

            std::vector<fs::path> files;
            ec.clear();
            for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            {
                if (isTileFile(it->path()))
                    files.push_back(it->path());
            }
            if (ec)
                return false;

            bool allRemoved = true;
            for (const fs::path& file : files)
            {
                fs::remove(file, ec);
                allRemoved = allRemoved && !ec;
            }
            return allRemoved;
        }

        // The folder of a set goes too, when nothing else is in it.
        bool removeTileSet(const std::string& folder, uint8_t set)
        {
            const bool allRemoved = removeTileFiles(folder);
            std::error_code ec;
            if (set != 0)
                fs::remove(folder, ec);
            return allRemoved;
        }
    }

    NavmeshTileCache::NavmeshTileCache(const std::string& directory)
        : directory(directory)
    {
        readFileFn = [](const std::string& path)
        {
            return resource::VirtualFileSystem::instance().readFile(path);
        };
        fileExistsFn = [](const std::string& path)
        {
            return resource::VirtualFileSystem::instance().exists(path);
        };
    }

    NavmeshTileCache::~NavmeshTileCache()
    {
        if (staged)
            removeTileSet(getTileFolder(tileSet), tileSet);
    }

    std::unique_ptr<NavmeshTileCache> NavmeshTileCache::createStaged(const std::string& directory)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return nullptr;

        auto result = std::make_unique<NavmeshTileCache>(directory);
        const std::string indexPath = result->getIndexPath();
        std::error_code ec;
        if (fs::status(indexPath, ec).type() != fs::file_type::not_found)
        {
            // Never guess which set is in use: the other one is emptied below.
            NavmeshTileIndex liveIndex;
            if (!result->loadIndex(liveIndex))
            {
                vfLogError("NavmeshTileCache: '{}' cannot be read, so its navmesh is not replaced. Choose another folder, "
                           "or delete that file.", indexPath);
                return nullptr;
            }
            result = std::make_unique<NavmeshTileCache>(directory);
            result->tileSet = liveIndex.tileSet == 1 ? 2 : 1;
        }
        else
        {
            result->tileSet = 1;
        }

        const std::string folder = result->getTileFolder(result->tileSet);
        if (!removeTileFiles(folder))
        {
            vfLogError("NavmeshTileCache: the old navmesh tiles in '{}' cannot be deleted", folder);
            return nullptr;
        }
        result->staged = true;
        return result;
    }

    bool NavmeshTileCache::commit(NavmeshTileIndex index)
    {
        if (!staged || !saveIndexOfKnownTiles(std::move(index)))
            return false;

        staged = false;
        // A file that stays belongs to no index. The next navmesh saved here empties its folder first.
        for (uint8_t set = 0; set <= LAST_TILE_SET; ++set)
        {
            if (set != tileSet)
                removeTileSet(getTileFolder(set), set);
        }
        return true;
    }

    void NavmeshTileCache::setFileAccess(FileReadFn read, FileExistsFn exists)
    {
        readFileFn = std::move(read);
        fileExistsFn = std::move(exists);
    }

    std::string NavmeshTileCache::getTileFolder(uint8_t set) const
    {
        return set == 0 ? directory : directory + "/tiles_" + std::to_string(set);
    }

    std::string NavmeshTileCache::getTilePath(const NavmeshTileCoord& coord) const
    {
        return getTileFolder(tileSet) + "/tile_" + std::to_string(coord.x) + "_" + std::to_string(coord.z) + ".vfNavTile";
    }

    std::string NavmeshTileCache::getTilePath(const NavmeshTileLodKey& key) const
    {
        return getTileFolder(tileSet) + "/tile_" + std::to_string(key.x) + "_" + std::to_string(key.z)
               + "_lod" + std::to_string(key.lod) + ".vfNavTile";
    }

    std::string NavmeshTileCache::getIndexPath() const
    {
        return directory + "/index.vfNavIndex";
    }

    bool NavmeshTileCache::saveTile(const NavmeshTileCoord& coord, const NavmeshTileData& data)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false; // pak is read-only — on-demand tiles stay in-memory in shipped builds

        std::string bytes;
        append(bytes, data.x);
        append(bytes, data.y);
        appendTileData(bytes, data);
        if (!writeFile(getTileFolder(tileSet), getTilePath(coord), bytes))
            return false;

        if (knownTiles.insert(coord).second)
            indexChanged = true;
        std::erase(removedTiles, coord);
        // They show the ground as it was before. The streamer uses LOD 0 where they are missing.
        removeLodFiles(coord);
        return true;
    }

    bool NavmeshTileCache::saveTile(const NavmeshTileLodKey& key, const NavmeshTileData& data)
    {
        if (key.lod == 0)
            return saveTile(NavmeshTileCoord{key.x, key.z}, data);
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false;

        std::string bytes;
        append(bytes, data.x);
        append(bytes, data.y);
        append(bytes, data.lod);
        appendTileData(bytes, data);
        if (!writeFile(getTileFolder(tileSet), getTilePath(key), bytes))
            return false;

        knownTileLods.insert(key);
        missingTileLods.erase(key);
        return true;
    }

    bool NavmeshTileCache::loadTile(const NavmeshTileCoord& coord, NavmeshTileData& outData)
    {
        const auto bytes = readFileFn(getTilePath(coord));
        BufferReader reader{bytes};
        outData.lod = 0;
        return reader.read(&outData.x, sizeof(outData.x)) && reader.read(&outData.y, sizeof(outData.y)) &&
               readTileData(reader, outData);
    }

    bool NavmeshTileCache::loadTile(const NavmeshTileLodKey& key, NavmeshTileData& outData)
    {
        if (key.lod == 0)
            return loadTile(NavmeshTileCoord{key.x, key.z}, outData);
        if (missingTileLods.contains(key))
            return false;

        const auto bytes = readFileFn(getTilePath(key));
        BufferReader reader{bytes};
        if (reader.read(&outData.x, sizeof(outData.x)) && reader.read(&outData.y, sizeof(outData.y)) &&
            reader.read(&outData.lod, sizeof(outData.lod)) && readTileData(reader, outData))
            return true;
        missingTileLods.insert(key);
        return false;
    }

    bool NavmeshTileCache::hasTile(const NavmeshTileCoord& coord) const
    {
        // Not by the file: one that no index lists would be neither loaded nor baked again.
        return knownTiles.contains(coord);
    }

    bool NavmeshTileCache::hasTileFile(const NavmeshTileCoord& coord) const
    {
        std::error_code ec;
        return fs::is_regular_file(getTilePath(coord), ec);
    }

    bool NavmeshTileCache::hasTile(const NavmeshTileLodKey& key) const
    {
        if (key.lod == 0)
            return hasTile(NavmeshTileCoord{key.x, key.z});
        return knownTileLods.contains(key) || fileExistsFn(getTilePath(key));
    }

    void NavmeshTileCache::removeTile(const NavmeshTileCoord& coord)
    {
        if (knownTiles.erase(coord) == 0)
            return;
        removedTiles.push_back(coord);
        indexChanged = true;
    }

    void NavmeshTileCache::removeLodFiles(const NavmeshTileCoord& coord)
    {
        for (uint8_t lod = 1; lod <= LAST_TILE_LOD; ++lod)
        {
            const NavmeshTileLodKey key{coord.x, coord.z, lod};
            knownTileLods.erase(key);
            std::error_code ec;
            fs::remove(getTilePath(key), ec);
            if (ec)
                vfLogWarning("NavmeshTileCache: the outdated '{}' cannot be deleted: {}", getTilePath(key), ec.message());
        }
    }

    bool NavmeshTileCache::saveIndex(const NavmeshTileIndex& index)
    {
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return false;

        std::string bytes;
        append(bytes, NAVMESH_FILE_MAGIC);
        append(bytes, NAVMESH_TILE_FILE_VERSION);
        append(bytes, index.settings);
        append(bytes, index.boundsMin);
        append(bytes, index.boundsMax);

        // Version 6: streaming block, written field-by-field (no struct padding)
        append(bytes, index.streaming.enabled);
        append(bytes, index.streaming.loadRadius);
        append(bytes, index.streaming.unloadRadius);
        append(bytes, index.streaming.maxLoadsPerFrame);
        append(bytes, index.streaming.maxUnloadsPerFrame);
        for (const float distance : index.streaming.lodDistances)
            append(bytes, distance);

        // Version 7
        append(bytes, tileSet);

        append(bytes, static_cast<uint32_t>(index.tileCoords.size()));
        for (const auto& coord : index.tileCoords)
        {
            append(bytes, coord.x);
            append(bytes, coord.z);
        }

        // Version 7
        append(bytes, static_cast<uint32_t>(index.generatedLinks.size()));
        for (const auto& link : index.generatedLinks)
            append(bytes, link);

        if (!writeFile(directory, getIndexPath(), bytes))
            return false;

        savedIndex = index;
        savedIndex->version = NAVMESH_TILE_FILE_VERSION;
        savedIndex->tileSet = tileSet;
        indexChanged = false;
        return true;
    }

    bool NavmeshTileCache::saveIndexOfKnownTiles(NavmeshTileIndex index)
    {
        index.tileCoords.assign(knownTiles.begin(), knownTiles.end());
        index.boundsMin = glm::vec3(0.0f);
        index.boundsMax = glm::vec3(0.0f);
        for (size_t i = 0; i < index.tileCoords.size(); ++i)
        {
            const NavmeshTileBounds tile = computeTileBounds(index.tileCoords[i], index.settings, -1000.0f, 1000.0f);
            index.boundsMin = i == 0 ? tile.min : glm::min(index.boundsMin, tile.min);
            index.boundsMax = i == 0 ? tile.max : glm::max(index.boundsMax, tile.max);
        }
        return saveIndex(index);
    }

    void NavmeshTileCache::saveIndexIfChanged()
    {
        if (!indexChanged || staged || !savedIndex || std::chrono::steady_clock::now() < indexRetryAt)
            return;

        if (!saveIndexOfKnownTiles(*savedIndex))
        {
            indexRetryAt = std::chrono::steady_clock::now() + INDEX_RETRY_DELAY;
            return;
        }

        for (const auto& coord : removedTiles)
        {
            std::error_code ec;
            fs::remove(getTilePath(coord), ec); // one that stays is in no index
            removeLodFiles(coord);
        }
        removedTiles.clear();
    }

    bool NavmeshTileCache::saveStreaming(const NavmeshIndexStreamingSettings& streaming)
    {
        if (staged || !savedIndex)
            return false;
        savedIndex->streaming = streaming;
        indexChanged = true;
        indexRetryAt = {};
        saveIndexIfChanged();
        return !indexChanged;
    }

    bool NavmeshTileCache::loadIndex(NavmeshTileIndex& outIndex)
    {
        auto bytes = readFileFn(getIndexPath());
        if (bytes.empty())
            return false;

        BufferReader reader{bytes};

        if (!reader.read(&outIndex.magic, sizeof(outIndex.magic)) || outIndex.magic != NAVMESH_FILE_MAGIC)
        {
            vfLogError("NavmeshTileCache: Invalid index file magic");
            return false;
        }

        if (!reader.read(&outIndex.version, sizeof(outIndex.version)) ||
            outIndex.version < NAVMESH_TILE_MIN_SUPPORTED_VERSION || outIndex.version > NAVMESH_TILE_FILE_VERSION)
        {
            vfLogError("NavmeshTileCache: Unsupported index version {}", outIndex.version);
            return false;
        }

        if (!reader.read(&outIndex.settings, sizeof(outIndex.settings)) ||
            !reader.read(&outIndex.boundsMin, sizeof(outIndex.boundsMin)) ||
            !reader.read(&outIndex.boundsMax, sizeof(outIndex.boundsMax)))
            return false;

        if (outIndex.version >= 6)
        {
            if (!reader.read(&outIndex.streaming.enabled, sizeof(outIndex.streaming.enabled)) ||
                !reader.read(&outIndex.streaming.loadRadius, sizeof(outIndex.streaming.loadRadius)) ||
                !reader.read(&outIndex.streaming.unloadRadius, sizeof(outIndex.streaming.unloadRadius)) ||
                !reader.read(&outIndex.streaming.maxLoadsPerFrame, sizeof(outIndex.streaming.maxLoadsPerFrame)) ||
                !reader.read(&outIndex.streaming.maxUnloadsPerFrame, sizeof(outIndex.streaming.maxUnloadsPerFrame)) ||
                !reader.read(outIndex.streaming.lodDistances, sizeof(outIndex.streaming.lodDistances)))
                return false;
        }
        else
        {
            // Version 5: no streaming block — defaults (streaming OFF)
            outIndex.streaming = NavmeshIndexStreamingSettings{};
        }

        outIndex.tileSet = 0;
        if (outIndex.version >= 7 &&
            (!reader.read(&outIndex.tileSet, sizeof(outIndex.tileSet)) || outIndex.tileSet > LAST_TILE_SET))
        {
            vfLogError("NavmeshTileCache: '{}' names no tile set that there is", getIndexPath());
            return false;
        }

        uint32_t count = 0;
        if (!reader.read(&count, sizeof(count)) || count > reader.remaining() / (2 * sizeof(int32_t)))
            return false;
        outIndex.tileCoords.resize(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            if (!reader.read(&outIndex.tileCoords[i].x, sizeof(int32_t)) ||
                !reader.read(&outIndex.tileCoords[i].z, sizeof(int32_t)))
                return false;
        }

        outIndex.generatedLinks.clear();
        if (outIndex.version >= 7)
        {
            if (!reader.read(&count, sizeof(count)) || count > reader.remaining() / sizeof(NavmeshOffMeshConnection))
                return false;
            outIndex.generatedLinks.resize(count);
            for (auto& link : outIndex.generatedLinks)
                reader.read(&link, sizeof(link));
        }

        knownTiles.clear();
        for (const auto& coord : outIndex.tileCoords)
        {
            knownTiles.insert(coord);
        }
        knownTileLods.clear();
        missingTileLods.clear();
        removedTiles.clear();
        tileSet = outIndex.tileSet;
        savedIndex = outIndex;
        indexChanged = false;

        return true;
    }

    void NavmeshTileCache::forEachTile(const std::function<void(const NavmeshTileCoord&)>& callback) const
    {
        for (const auto& coord : knownTiles)
        {
            callback(coord);
        }
    }
}
