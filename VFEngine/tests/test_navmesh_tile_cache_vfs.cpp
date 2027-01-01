#include <doctest.h>
#include <navigation/NavmeshTileCache.hpp>
#include <navigation/NavmeshData.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================
// NavmeshTileCache disk format + injectable read path (the same
// seam the VirtualFileSystem uses to serve tiles from .vfpak in
// shipped builds): index round-trip incl. streaming block,
// v5 and v6 back-compat, in-memory reads, missing tiles, and the
// tile sets that a whole new navmesh is written to (VK-1979)
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    struct TempDir
    {
        fs::path path;

        explicit TempDir(const char* name)
            : path(fs::temp_directory_path() / name)
        {
            fs::remove_all(path);
            fs::create_directories(path);
        }

        ~TempDir()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }

        std::string str() const { return path.string(); }
    };

    navigation::NavmeshTileData makeTile(int x, int z, uint8_t fill)
    {
        navigation::NavmeshTileData tile;
        tile.x = x;
        tile.y = z;
        tile.data = {fill, fill, fill, fill};
        tile.dataSize = static_cast<uint32_t>(tile.data.size());
        return tile;
    }

    // Every file under dir, in its folders too: relative path -> bytes
    std::map<std::string, std::string> snapshotOf(const fs::path& dir)
    {
        std::map<std::string, std::string> files;
        for (const auto& entry : fs::recursive_directory_iterator(dir))
        {
            if (!entry.is_regular_file())
                continue;
            std::ifstream in(entry.path(), std::ios::binary);
            files[fs::relative(entry.path(), dir).generic_string()] =
                std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        return files;
    }

    void writeText(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }

    // A navmesh of one-byte tiles, saved the way a bake or "Save Navmesh" does it
    bool replaceNavmesh(const std::string& directory, const std::vector<navigation::NavmeshTileCoord>& coords, uint8_t fill)
    {
        auto staged = navigation::NavmeshTileCache::createStaged(directory);
        if (!staged)
            return false;
        for (const auto& coord : coords)
        {
            if (!staged->saveTile(coord, makeTile(coord.x, coord.z, fill)))
                return false;
        }
        return staged->commit({});
    }

    navigation::NavmeshOffMeshConnection makeDropLink(const glm::vec3& start)
    {
        navigation::NavmeshOffMeshConnection link;
        link.start = start;
        link.end = start + glm::vec3(0.5f, -3.0f, 0.0f);
        link.radius = 0.4f;
        link.direction = 1;
        link.areaType = types::NAVMESH_AREA_DROP;
        link.flags = 0x0102;
        link.userID = 100001;
        return link;
    }

    // The bytes of an index file before version 7
    std::vector<uint8_t> makeOldIndex(uint32_t version, const std::vector<navigation::NavmeshTileCoord>& coords)
    {
        std::vector<uint8_t> bytes;
        const auto append = [&bytes](const auto& value)
        {
            const auto* p = reinterpret_cast<const uint8_t*>(&value);
            bytes.insert(bytes.end(), p, p + sizeof(value));
        };
        append(navigation::NAVMESH_FILE_MAGIC);
        append(version);
        append(types::NavmeshBakeSettings{});
        append(glm::vec3(0.0f, -1000.0f, 0.0f));
        append(glm::vec3(64.0f, 1000.0f, 64.0f));
        if (version >= 6)
        {
            append(uint8_t{1}); // streaming on
            append(320.0f);
            append(400.0f);
            append(int32_t{5});
            append(int32_t{3});
            for (const float distance : {100.0f, 200.0f, 300.0f})
                append(distance);
        }
        append(static_cast<uint32_t>(coords.size()));
        for (const auto& coord : coords)
        {
            append(coord.x);
            append(coord.z);
        }
        return bytes;
    }

    // Slurps every file under dir into a path->bytes map (normalized to '/')
    std::unordered_map<std::string, std::vector<uint8_t>> slurpDirectory(const fs::path& dir)
    {
        std::unordered_map<std::string, std::vector<uint8_t>> files;
        for (const auto& entry : fs::directory_iterator(dir))
        {
            if (!entry.is_regular_file())
                continue;
            std::ifstream in(entry.path(), std::ios::binary | std::ios::ate);
            std::vector<uint8_t> bytes(static_cast<size_t>(in.tellg()));
            in.seekg(0);
            in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

            std::string key = entry.path().string();
            for (char& c : key)
                if (c == '\\') c = '/';
            files[key] = std::move(bytes);
        }
        return files;
    }

    void useInMemoryFiles(navigation::NavmeshTileCache& cache,
                          const std::unordered_map<std::string, std::vector<uint8_t>>& files)
    {
        auto normalize = [](std::string path)
        {
            for (char& c : path)
                if (c == '\\') c = '/';
            return path;
        };
        cache.setFileAccess(
            [&files, normalize](const std::string& path) -> std::vector<uint8_t>
            {
                auto it = files.find(normalize(path));
                return it != files.end() ? it->second : std::vector<uint8_t>{};
            },
            [&files, normalize](const std::string& path)
            {
                return files.count(normalize(path)) > 0;
            });
    }
}

TEST_SUITE("NavmeshTileCacheVFS")
{
    TEST_CASE("the index round-trips the streaming block")
    {
        TempDir dir("vf_test_navcache_roundtrip");

        navigation::NavmeshTileIndex index;
        index.streaming.enabled = 1;
        index.streaming.loadRadius = 320.0f;
        index.streaming.unloadRadius = 400.0f;
        index.streaming.maxLoadsPerFrame = 5;
        index.streaming.maxUnloadsPerFrame = 3;
        index.streaming.lodDistances[0] = 100.0f;
        index.streaming.lodDistances[1] = 200.0f;
        index.streaming.lodDistances[2] = 300.0f;
        index.tileCoords = {{0, 0}, {1, 0}, {-2, 3}};

        {
            navigation::NavmeshTileCache cache(dir.str());
            CHECK(cache.saveIndex(index));
        }

        navigation::NavmeshTileCache cache(dir.str());
        navigation::NavmeshTileIndex loaded;
        REQUIRE(cache.loadIndex(loaded));

        CHECK(loaded.version == navigation::NAVMESH_TILE_FILE_VERSION);
        CHECK(loaded.streaming.enabled == 1);
        CHECK(loaded.streaming.loadRadius == doctest::Approx(320.0f));
        CHECK(loaded.streaming.unloadRadius == doctest::Approx(400.0f));
        CHECK(loaded.streaming.maxLoadsPerFrame == 5);
        CHECK(loaded.streaming.maxUnloadsPerFrame == 3);
        CHECK(loaded.streaming.lodDistances[2] == doctest::Approx(300.0f));
        REQUIRE(loaded.tileCoords.size() == 3);
        CHECK(loaded.tileCoords[2].x == -2);
        CHECK(loaded.tileCoords[2].z == 3);
        CHECK(loaded.generatedLinks.empty());
    }

    TEST_CASE("VK-1969: the index keeps the generated drop links, also when its tiles change")
    {
        TempDir dir("vf_test_navcache_links");
        {
            auto staged = navigation::NavmeshTileCache::createStaged(dir.str());
            REQUIRE(staged);
            REQUIRE(staged->saveTile(navigation::NavmeshTileCoord{0, 0}, makeTile(0, 0, 0xA1)));
            navigation::NavmeshTileIndex index;
            index.generatedLinks = {makeDropLink({1.0f, 3.0f, 2.0f}), makeDropLink({-5.0f, 4.0f, 6.0f})};
            REQUIRE(staged->commit(index));
        }

        const auto checkLinks = [&dir]
        {
            navigation::NavmeshTileCache cache(dir.str());
            navigation::NavmeshTileIndex loaded;
            REQUIRE(cache.loadIndex(loaded));
            REQUIRE(loaded.generatedLinks.size() == 2);
            CHECK((loaded.generatedLinks[0].start == glm::vec3(1.0f, 3.0f, 2.0f)));
            const auto& link = loaded.generatedLinks[1];
            CHECK((link.start == glm::vec3(-5.0f, 4.0f, 6.0f)));
            CHECK((link.end == glm::vec3(-4.5f, 1.0f, 6.0f)));
            CHECK(link.radius == 0.4f);
            CHECK(link.direction == 1);
            CHECK(link.areaType == types::NAVMESH_AREA_DROP);
            CHECK(link.flags == 0x0102);
            CHECK(link.userID == 100001);
        };
        checkLinks();

        navigation::NavmeshTileCache cache(dir.str());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        REQUIRE(cache.saveTile(navigation::NavmeshTileCoord{1, 0}, makeTile(1, 0, 0xB2)));
        cache.saveIndexIfChanged();
        checkLinks();

        std::unordered_map<std::string, std::vector<uint8_t>> files;
        for (const auto& [path, bytes] : slurpDirectory(dir.path))
            files["damaged/" + fs::path(path).filename().string()] = bytes;
        auto& bytes = files["damaged/index.vfNavIndex"];
        const size_t countAt = bytes.size() - 2 * sizeof(navigation::NavmeshOffMeshConnection) - sizeof(uint32_t);
        SUBCASE("the count is too large") { bytes[countAt] = 3; }
        SUBCASE("the end is missing") { bytes.pop_back(); }
        navigation::NavmeshTileCache damaged("damaged");
        useInMemoryFiles(damaged, files);
        CHECK_FALSE(damaged.loadIndex(index));
    }

    TEST_CASE("tiles and index resolve through an injected reader (pak-style)")
    {
        TempDir dir("vf_test_navcache_inmem");

        navigation::NavmeshTileIndex index;
        index.streaming.enabled = 1;
        index.tileCoords = {{0, 0}, {1, 2}};

        {
            navigation::NavmeshTileCache writer(dir.str());
            CHECK(writer.saveTile(navigation::NavmeshTileCoord{0, 0}, makeTile(0, 0, 0xAB)));
            CHECK(writer.saveTile(navigation::NavmeshTileCoord{1, 2}, makeTile(1, 2, 0xCD)));
            CHECK(writer.saveIndex(index));
        }

        // Move everything into memory and delete the directory — reads must now
        // come exclusively from the injected functions
        auto files = slurpDirectory(dir.path);
        fs::remove_all(dir.path);
        REQUIRE(files.size() == 3);

        navigation::NavmeshTileCache cache(dir.str());
        useInMemoryFiles(cache, files);

        navigation::NavmeshTileIndex loaded;
        REQUIRE(cache.loadIndex(loaded));
        CHECK(loaded.tileCoords.size() == 2);

        navigation::NavmeshTileData tile;
        REQUIRE(cache.loadTile(navigation::NavmeshTileCoord{1, 2}, tile));
        CHECK(tile.x == 1);
        CHECK(tile.y == 2);
        REQUIRE(tile.dataSize == 4);
        CHECK(tile.data[0] == 0xCD);

        CHECK(cache.hasTile(navigation::NavmeshTileCoord{0, 0}));
        CHECK_FALSE(cache.hasTile(navigation::NavmeshTileCoord{9, 9}));
        CHECK_FALSE(cache.loadTile(navigation::NavmeshTileCoord{9, 9}, tile));
    }

    TEST_CASE("version 5 index loads with streaming defaults (off)")
    {
        std::unordered_map<std::string, std::vector<uint8_t>> files;
        files["legacy/index.vfNavIndex"] = makeOldIndex(5, {{0, 1}});

        navigation::NavmeshTileCache cache("legacy");
        useInMemoryFiles(cache, files);

        navigation::NavmeshTileIndex loaded;
        REQUIRE(cache.loadIndex(loaded));
        CHECK(loaded.version == 5);
        CHECK(loaded.streaming.enabled == 0); // default: streaming OFF
        CHECK(loaded.tileSet == 0);
        REQUIRE(loaded.tileCoords.size() == 1);
        CHECK(loaded.tileCoords[0].z == 1);
    }

    TEST_CASE("version 6 index loads with its streaming block and the tiles beside it")
    {
        std::unordered_map<std::string, std::vector<uint8_t>> files;
        files["legacy/index.vfNavIndex"] = makeOldIndex(6, {{0, 1}, {4, -2}});

        navigation::NavmeshTileCache cache("legacy");
        useInMemoryFiles(cache, files);

        navigation::NavmeshTileIndex loaded;
        loaded.generatedLinks = {makeDropLink({1.0f, 3.0f, 2.0f})}; // of another navmesh
        REQUIRE(cache.loadIndex(loaded));
        CHECK(loaded.version == 6);
        CHECK(loaded.generatedLinks.empty());
        CHECK(loaded.streaming.enabled == 1);
        CHECK(loaded.streaming.maxUnloadsPerFrame == 3);
        CHECK(loaded.tileSet == 0);
        REQUIRE(loaded.tileCoords.size() == 2);
        CHECK(loaded.tileCoords[1].x == 4);
        CHECK(loaded.tileCoords[1].z == -2);
    }

    TEST_CASE("VK-1979: a damaged index is an error, not a request for gigabytes")
    {
        std::unordered_map<std::string, std::vector<uint8_t>> files;
        auto& bytes = files["damaged/index.vfNavIndex"];
        bytes = makeOldIndex(6, {{0, 1}});
        const size_t countAt = bytes.size() - 3 * sizeof(int32_t);

        navigation::NavmeshTileCache cache("damaged");
        useInMemoryFiles(cache, files);
        navigation::NavmeshTileIndex loaded;
        REQUIRE(cache.loadIndex(loaded));

        SUBCASE("the count is too large") { std::memset(bytes.data() + countAt, 0xFF, sizeof(uint32_t)); }
        SUBCASE("the end is missing") { bytes.pop_back(); }
        CHECK_FALSE(cache.loadIndex(loaded));
    }

    TEST_CASE("unsupported versions and bad magic are rejected")
    {
        std::unordered_map<std::string, std::vector<uint8_t>> files;

        uint32_t badMagic = 0x12345678;
        uint32_t version = navigation::NAVMESH_TILE_FILE_VERSION;
        std::vector<uint8_t> bad(sizeof(badMagic) + sizeof(version));
        std::memcpy(bad.data(), &badMagic, sizeof(badMagic));
        std::memcpy(bad.data() + sizeof(badMagic), &version, sizeof(version));
        files["bad/index.vfNavIndex"] = bad;

        uint32_t magic = navigation::NAVMESH_FILE_MAGIC;
        uint32_t oldVersion = 4; // below NAVMESH_TILE_MIN_SUPPORTED_VERSION
        std::vector<uint8_t> old(sizeof(magic) + sizeof(oldVersion));
        std::memcpy(old.data(), &magic, sizeof(magic));
        std::memcpy(old.data() + sizeof(magic), &oldVersion, sizeof(oldVersion));
        files["old/index.vfNavIndex"] = old;

        navigation::NavmeshTileIndex loaded;

        navigation::NavmeshTileCache badCache("bad");
        useInMemoryFiles(badCache, files);
        CHECK_FALSE(badCache.loadIndex(loaded));

        navigation::NavmeshTileCache oldCache("old");
        useInMemoryFiles(oldCache, files);
        CHECK_FALSE(oldCache.loadIndex(loaded));
    }

    TEST_CASE("LOD tiles round-trip through the injected reader")
    {
        TempDir dir("vf_test_navcache_lod");

        navigation::NavmeshTileLodKey lodKey{2, 3, 1};
        navigation::NavmeshTileData tile = makeTile(2, 3, 0x5A);
        tile.lod = 1;

        {
            navigation::NavmeshTileCache writer(dir.str());
            CHECK(writer.saveTile(lodKey, tile));
        }

        auto files = slurpDirectory(dir.path);
        fs::remove_all(dir.path);

        navigation::NavmeshTileCache cache(dir.str());
        useInMemoryFiles(cache, files);

        navigation::NavmeshTileData loaded;
        REQUIRE(cache.loadTile(lodKey, loaded));
        CHECK(loaded.lod == 1);
        CHECK(loaded.data[0] == 0x5A);
        CHECK(cache.hasTile(lodKey));
    }

    TEST_CASE("VK-1979: a coarse tile that is not there is looked for once, until it is saved")
    {
        TempDir dir("vf_test_navcache_missing_lod");
        const navigation::NavmeshTileLodKey key{2, 3, 1};
        navigation::NavmeshTileCache cache(dir.str());
        int reads = 0;
        cache.setFileAccess(
            [&reads](const std::string& path)
            {
                ++reads;
                std::ifstream in(path, std::ios::binary);
                return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            },
            [](const std::string& path) { return fs::exists(path); });

        navigation::NavmeshTileData tile;
        for (int frame = 0; frame < 3; ++frame)
            CHECK_FALSE(cache.loadTile(key, tile));
        CHECK(reads == 1);

        tile = makeTile(2, 3, 0x5A);
        tile.lod = 1;
        REQUIRE(cache.saveTile(key, tile));
        REQUIRE(cache.loadTile(key, tile));
        CHECK(tile.data[0] == 0x5A);

        REQUIRE(cache.saveTile(navigation::NavmeshTileCoord{2, 3}, makeTile(2, 3, 0x6B))); // drops the coarse one
        CHECK_FALSE(cache.loadTile(key, tile));
    }

    TEST_CASE("VK-1979: a whole new navmesh replaces the old one with the write of the index")
    {
        TempDir dir("vf_test_navcache_replace");
        REQUIRE(replaceNavmesh(dir.str(), {{0, 0}, {1, 0}}, 0xA1));
        const auto old = snapshotOf(dir.path);
        REQUIRE(old.size() == 3);
        CHECK(old.contains("tiles_1/tile_1_0.vfNavTile"));

        auto staged = navigation::NavmeshTileCache::createStaged(dir.str());
        REQUIRE((staged != nullptr));
        CHECK(staged->saveTile(navigation::NavmeshTileCoord{0, 0}, makeTile(0, 0, 0xB2)));
        CHECK(staged->saveTile(navigation::NavmeshTileCoord{0, 7}, makeTile(0, 7, 0xB2)));

        // Until the commit whoever opens the folder finds the old navmesh.
        for (const auto& [path, bytes] : old)
        {
            CAPTURE(path);
            CHECK((snapshotOf(dir.path)[path] == bytes));
        }
        navigation::NavmeshTileData tile;
        {
            navigation::NavmeshTileCache reader(dir.str());
            navigation::NavmeshTileIndex index;
            REQUIRE(reader.loadIndex(index));
            CHECK(index.tileSet == 1);
            CHECK(index.tileCoords.size() == 2);
            REQUIRE(reader.loadTile(navigation::NavmeshTileCoord{0, 0}, tile));
            CHECK(tile.data[0] == 0xA1);
        }

        REQUIRE(staged->commit({}));
        const auto now = snapshotOf(dir.path);
        CHECK(now.size() == 3);
        CHECK(now.contains("index.vfNavIndex"));
        CHECK(now.contains("tiles_2/tile_0_0.vfNavTile"));
        CHECK(now.contains("tiles_2/tile_0_7.vfNavTile"));
        CHECK_FALSE(fs::exists(dir.path / "tiles_1"));

        navigation::NavmeshTileCache reader(dir.str());
        navigation::NavmeshTileIndex index;
        REQUIRE(reader.loadIndex(index));
        CHECK(index.tileSet == 2);
        CHECK(index.tileCoords.size() == 2);
        REQUIRE(reader.loadTile(navigation::NavmeshTileCoord{0, 7}, tile));
        CHECK(tile.data[0] == 0xB2);

        // The bounds span the tiles (0, 0) to (0, 7).
        const float tileWorldSize = index.settings.tileSize * index.settings.cellSize;
        CHECK(index.boundsMin.x == doctest::Approx(0.0f));
        CHECK(index.boundsMin.z == doctest::Approx(0.0f));
        CHECK(index.boundsMax.x == doctest::Approx(tileWorldSize));
        CHECK(index.boundsMax.z == doctest::Approx(8.0f * tileWorldSize));

        // The two sets take turns.
        staged.reset();
        REQUIRE(replaceNavmesh(dir.str(), {{5, 5}}, 0xC3));
        CHECK(fs::exists(dir.path / "tiles_1" / "tile_5_5.vfNavTile"));
        CHECK_FALSE(fs::exists(dir.path / "tiles_2"));
    }

    TEST_CASE("VK-1979: a tile set that is not committed leaves nothing")
    {
        TempDir dir("vf_test_navcache_dropped");
        REQUIRE(replaceNavmesh(dir.str(), {{0, 0}}, 0xA1));
        const auto old = snapshotOf(dir.path);

        auto staged = navigation::NavmeshTileCache::createStaged(dir.str());
        REQUIRE((staged != nullptr));
        CHECK(staged->saveTile(navigation::NavmeshTileCoord{0, 0}, makeTile(0, 0, 0xB2)));
        CHECK(staged->saveTile(navigation::NavmeshTileLodKey{0, 0, 1}, makeTile(0, 0, 0xB2)));
        REQUIRE(fs::exists(dir.path / "tiles_2" / "tile_0_0_lod1.vfNavTile"));
        staged.reset();

        CHECK((snapshotOf(dir.path) == old));
        CHECK_FALSE(fs::exists(dir.path / "tiles_2"));
    }

    TEST_CASE("VK-1979: a navmesh of an older version is replaced whole, and nothing else in its folder")
    {
        TempDir dir("vf_test_navcache_old_version");
        {
            navigation::NavmeshTileCache writer(dir.str());
            CHECK(writer.saveTile(navigation::NavmeshTileCoord{0, 1}, makeTile(0, 1, 0xA1)));
            CHECK(writer.saveTile(navigation::NavmeshTileLodKey{0, 1, 2}, makeTile(0, 1, 0xA1)));
        }
        const auto index = makeOldIndex(6, {{0, 1}});
        writeText(dir.path / "index.vfNavIndex", std::string(index.begin(), index.end()));
        writeText(dir.path / "index.vfNavIndex.vfmeta", "{}");
        writeText(dir.path / "tile_notes.txt", "mine");
        writeText(dir.path / "tiles_1" / "readme.txt", "mine too");

        REQUIRE(replaceNavmesh(dir.str(), {{9, 9}}, 0xB2));

        const auto now = snapshotOf(dir.path);
        CHECK(now.size() == 5);
        CHECK(now.contains("index.vfNavIndex"));
        CHECK(now.contains("index.vfNavIndex.vfmeta")); // the GUID that scenes name it by
        CHECK(now.contains("tile_notes.txt"));
        CHECK(now.contains("tiles_1/readme.txt"));
        CHECK(now.contains("tiles_1/tile_9_9.vfNavTile"));
    }

    TEST_CASE("VK-1979: a navmesh whose index cannot be read is not replaced")
    {
        TempDir dir("vf_test_navcache_unreadable");
        writeText(dir.path / "index.vfNavIndex", "not an index");
        writeText(dir.path / "tiles_1" / "tile_0_0.vfNavTile", "one");
        writeText(dir.path / "tiles_2" / "tile_0_0.vfNavTile", "two");
        const auto old = snapshotOf(dir.path);

        CHECK((navigation::NavmeshTileCache::createStaged(dir.str()) == nullptr));
        CHECK((snapshotOf(dir.path) == old));
    }

    TEST_CASE("VK-1979: what a crash left of a bake does not get into the next one")
    {
        TempDir dir("vf_test_navcache_leftovers");
        writeText(dir.path / "tiles_1" / "tile_7_7.vfNavTile", "old");
        writeText(dir.path / "tiles_1" / "tile_7_8.vfNavTile.tmp", "half");

        REQUIRE(replaceNavmesh(dir.str(), {{0, 0}}, 0xB2));
        const auto now = snapshotOf(dir.path);
        CHECK(now.size() == 2);
        CHECK(now.contains("tiles_1/tile_0_0.vfNavTile"));

        // A set that the index does not name is not looked at either.
        navigation::NavmeshTileCache reader(dir.str());
        navigation::NavmeshTileIndex index;
        REQUIRE(reader.loadIndex(index));
        CHECK_FALSE(reader.hasTile(navigation::NavmeshTileCoord{7, 7}));
    }

    TEST_CASE("VK-1979: a write that fails keeps the old navmesh")
    {
        TempDir dir("vf_test_navcache_write_fails");
        REQUIRE(replaceNavmesh(dir.str(), {{0, 0}}, 0xA1));
        const auto old = snapshotOf(dir.path);

        auto staged = navigation::NavmeshTileCache::createStaged(dir.str());
        REQUIRE((staged != nullptr));
        // A folder in the place of the file: no file can replace it.
        fs::create_directories(dir.path / "tiles_2" / "tile_1_1.vfNavTile" / "in the way");
        CHECK(staged->saveTile(navigation::NavmeshTileCoord{0, 0}, makeTile(0, 0, 0xB2)));
        CHECK_FALSE(staged->saveTile(navigation::NavmeshTileCoord{1, 1}, makeTile(1, 1, 0xB2)));
        CHECK_FALSE(staged->hasTile(navigation::NavmeshTileCoord{1, 1}));
        CHECK(staged->getTileCount() == 1);
        staged.reset();
        CHECK((snapshotOf(dir.path) == old));
    }

    TEST_CASE("VK-1979: the index follows the tiles that are added and removed")
    {
        TempDir dir("vf_test_navcache_follow");
        REQUIRE(replaceNavmesh(dir.str(), {{0, 0}, {1, 0}}, 0xA1));

        navigation::NavmeshTileCache cache(dir.str());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(cache.saveTile(navigation::NavmeshTileCoord{2, 3}, makeTile(2, 3, 0xB2)));
        cache.removeTile({0, 0});
        cache.removeTile({8, 8}); // not in it
        CHECK_FALSE(cache.hasTile(navigation::NavmeshTileCoord{0, 0}));
        CHECK(fs::exists(dir.path / "tiles_1" / "tile_0_0.vfNavTile")); // the index still lists it
        cache.saveIndexIfChanged();
        CHECK_FALSE(fs::exists(dir.path / "tiles_1" / "tile_0_0.vfNavTile"));

        navigation::NavmeshTileCache reader(dir.str());
        REQUIRE(reader.loadIndex(index));
        CHECK(index.tileSet == 1);
        CHECK(index.tileCoords.size() == 2);
        CHECK(reader.hasTile(navigation::NavmeshTileCoord{1, 0}));
        CHECK(reader.hasTile(navigation::NavmeshTileCoord{2, 3}));
        const float tileWorldSize = index.settings.tileSize * index.settings.cellSize;
        CHECK(index.boundsMin.x == doctest::Approx(tileWorldSize));
        CHECK(index.boundsMax.z == doctest::Approx(4.0f * tileWorldSize));

        // Nothing new: the file is left alone.
        const auto written = fs::last_write_time(dir.path / "index.vfNavIndex");
        CHECK(cache.saveTile(navigation::NavmeshTileCoord{2, 3}, makeTile(2, 3, 0xC3)));
        cache.saveIndexIfChanged();
        CHECK((fs::last_write_time(dir.path / "index.vfNavIndex") == written));
    }

    TEST_CASE("VK-1979: a rebuilt tile drops its coarse versions")
    {
        TempDir dir("vf_test_navcache_rebuilt_lods");
        const navigation::NavmeshTileCoord coord{2, 3};
        const navigation::NavmeshTileLodKey coarse{2, 3, 2};
        navigation::NavmeshTileCache cache(dir.str());
        CHECK(cache.saveTile(coord, makeTile(2, 3, 0xA1)));
        CHECK(cache.saveTile(coarse, makeTile(2, 3, 0xA1)));
        REQUIRE(cache.hasTile(coarse));

        CHECK(cache.saveTile(coord, makeTile(2, 3, 0xB2)));
        CHECK_FALSE(cache.hasTile(coarse));
        CHECK_FALSE(fs::exists(dir.path / "tile_2_3_lod2.vfNavTile"));
    }

    TEST_CASE("VK-1979: LOD 0 is the same file for both kinds of key")
    {
        // The two file layouts differ by one byte: a coarse tile could not switch back to LOD 0.
        TempDir dir("vf_test_navcache_lod0_key");
        navigation::NavmeshTileCache cache(dir.str());
        CHECK(cache.saveTile(navigation::NavmeshTileCoord{2, 3}, makeTile(2, 3, 0xA1)));

        const navigation::NavmeshTileLodKey key{2, 3, 0};
        CHECK(cache.hasTile(key));
        navigation::NavmeshTileData tile;
        REQUIRE(cache.loadTile(key, tile));
        CHECK(tile.lod == 0);
        REQUIRE(tile.dataSize == 4);
        CHECK(tile.data[3] == 0xA1);
    }
}
