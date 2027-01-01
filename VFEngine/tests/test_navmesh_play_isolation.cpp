#include <doctest.h>
#include <impl/navmesh/NavmeshTileManager.hpp>
#include <providers/navmesh/INavmeshProvider.hpp>
#include <types/NavmeshTypes.hpp>
#include <threading/JobSystem.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <thread>
#include <vector>

// ============================================================
// VK-1422: runtime navmesh tile rebuilds (obstacle carving,
// on-demand streaming) must stay in-memory during play and must
// NOT write back to the authored .vfNavTile assets. The dirty-tile
// rebuild still applies in memory (addNavmeshTile) either way.
//
// VK-1979: which files a rebuild, a save and a scene bake may touch.
//
// The test must be deterministic whether the process-wide JobSystem is
// initialized by an earlier suite or not.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    constexpr int kMaxDirtyTileBakePumpFrames = 5000;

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
    };

    struct RebuildResult
    {
        bool bakeCompleted = false;
        bool wroteToDisk = false;
        int addedTiles = 0;
    };

    // Minimal provider: records how many tiles were applied in-memory.
    class CountingProvider : public services::INavmeshProvider
    {
    public:
        int addedTiles = 0;
        int removedTiles = 0;
        std::vector<navigation::NavmeshTileData> residentTiles; // what serializeNavmesh() answers
        bool nothingToWalkOn = false;
        bool buildFails = false;
        std::atomic<int> builds{0};
        std::atomic<bool> holdBuilds{false}; // no build ends while this is set

        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }

        bool buildNavmesh(const navigation::NavmeshInputGeometry&,
                          const types::NavmeshBakeSettings&,
                          const navigation::OffMeshConnectionsMap&,
                          const navigation::AreaModifiersMap&) override { return true; }
        types::NavmeshBakeProgress getBuildProgress() const override { return {}; }

        bool initTiledNavmesh(const types::NavmeshBakeSettings&,
                              const glm::vec3&, const glm::vec3&) override { return true; }
        navigation::NavmeshTileData buildSingleTile(int tx, int tz,
                                                    const navigation::NavmeshInputGeometry&,
                                                    const types::NavmeshBakeSettings&,
                                                    const navigation::NavmeshOffMeshConnections&,
                                                    const std::vector<navigation::NavmeshAreaModifier>&,
                                                    uint8_t) override
        {
            ++builds;
            while (holdBuilds)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            navigation::NavmeshTileData tile;
            tile.x = tx;
            tile.y = tz;
            tile.buildFailed = buildFails;
            if (buildFails || nothingToWalkOn)
                return tile;
            tile.data = {1, 2, 3, 4};
            tile.dataSize = 4;
            return tile;
        }
        bool addNavmeshTile(const navigation::NavmeshTileData&) override
        {
            ++addedTiles;
            return true;
        }
        bool removeNavmeshTile(int, int) override
        {
            ++removedTiles;
            return true;
        }

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return residentTiles; }
        bool deserializeNavmesh(const navigation::NavmeshFileHeader&,
                                const std::vector<navigation::NavmeshTileData>&) override { return true; }
        bool hasNavmesh() const override { return true; }
        void clearNavmesh() override {}

        navigation::NavPath findPath(const glm::vec3&, const glm::vec3&, float, float) override { return {}; }
        navigation::NavmeshRaycastResult navmeshRaycast(const glm::vec3&, const glm::vec3&) override { return {}; }
        glm::vec3 getClosestPoint(const glm::vec3& point, float) override { return point; }
        bool isPointOnNavmesh(const glm::vec3&, float) override { return false; }

        int addCrowdAgent(const glm::vec3&, float, float, float, float) override { return -1; }
        void removeCrowdAgent(int) override {}
        void setCrowdAgentTarget(int, const glm::vec3&) override {}
        void stopCrowdAgent(int) override {}
        void updateCrowdAgentParams(int, float, float) override {}
        glm::vec3 getCrowdAgentPosition(int) const override { return {}; }
        glm::vec3 getCrowdAgentVelocity(int) const override { return {}; }
        float getCrowdAgentMaxSpeed(int) const override { return 0.0f; }
        void updateCrowd(float) override {}
        bool overrideCrowdAgentVelocity(int, const glm::vec3&) override { return false; }

        void configureCrowdFilter(int, const float*, int) override {}
        void setCrowdAgentFilterType(int, uint8_t) override {}

        void onTileAdded(int, int) override {}
        void onTileRemoved(int, int) override {}

        void getDebugMesh(std::vector<glm::vec3>&, std::vector<uint32_t>&) const override {}
    };

    // Non-empty geometry so processDirtyTiles bakes (instead of taking the
    // empty-geometry -> removeNavmeshTile branch).
    services::NavmeshTileManager::CollectGeometryFunc makeTriangleGeometry()
    {
        return [](const navigation::NavmeshTileBounds& bounds,
                  const types::NavmeshBakeSettings&,
                  navigation::NavmeshInputGeometry& outGeometry)
        {
            outGeometry.addVertex(bounds.min);
            outGeometry.addVertex({bounds.max.x, bounds.min.y, bounds.min.z});
            outGeometry.addVertex({bounds.min.x, bounds.min.y, bounds.max.z});
            outGeometry.addTriangle(0, 1, 2);
        };
    }

    navigation::NavmeshTileData makeTile(int x, int z, uint8_t fill)
    {
        navigation::NavmeshTileData tile;
        tile.x = x;
        tile.y = z;
        tile.data = {fill, fill, fill, fill};
        tile.dataSize = 4;
        return tile;
    }

    // A navmesh on disk with these tiles beside its index
    void writeNavmesh(const fs::path& dir, const std::vector<navigation::NavmeshTileCoord>& coords, uint8_t fill = 0xA1,
                      bool streaming = false)
    {
        navigation::NavmeshTileCache cache(dir.string());
        for (const auto& coord : coords)
            REQUIRE(cache.saveTile(coord, makeTile(coord.x, coord.z, fill)));
        navigation::NavmeshTileIndex index;
        index.streaming.enabled = streaming ? 1 : 0;
        index.tileCoords = coords;
        REQUIRE(cache.saveIndex(index));
    }

    // Loads an empty one: what is rebuilt goes beside its index.
    void loadEmptyNavmesh(services::NavmeshTileManager& manager, types::NavmeshBakeSettings& settings, const fs::path& dir)
    {
        writeNavmesh(dir, {});
        REQUIRE(manager.loadNavmeshTiled(dir.string(), settings));
    }

    // Tile -> first byte of its data, as a later load finds it
    std::map<std::pair<int, int>, int> tilesOnDisk(const fs::path& dir)
    {
        navigation::NavmeshTileCache cache(dir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        std::map<std::pair<int, int>, int> result;
        for (const auto& coord : index.tileCoords)
        {
            navigation::NavmeshTileData tile;
            const bool readable = cache.loadTile(coord, tile) && !tile.data.empty();
            result[{coord.x, coord.z}] = readable ? tile.data.front() : -1;
        }
        return result;
    }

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

    bool pumpDirtyTileBake(services::NavmeshTileManager& manager)
    {
        for (int frame = 0; frame < kMaxDirtyTileBakePumpFrames; ++frame)
        {
            manager.processDirtyTiles();
            manager.pollTileBakeCompletions();

            if (manager.getPendingBakeCount() == 0)
            {
                manager.pollTileBakeCompletions();
                return true;
            }

            std::this_thread::yield();
        }

        manager.pollTileBakeCompletions();
        return manager.getPendingBakeCount() == 0;
    }

    struct JobSystemScope
    {
        JobSystemScope() { threading::JobSystem::instance().init(4); }
        ~JobSystemScope() { threading::JobSystem::instance().shutdown(); }
    };

    // For work on worker threads: a busy machine starts a job late.
    template <typename Done>
    bool waitUntil(Done isDone)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!isDone())
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // Rebuilds tile (3,4) through the dirty-tile path and reports whether the
    // tile file landed on disk. The tile is applied in-memory regardless.
    RebuildResult rebuildDirtyTileWritesToDisk(bool playMode, const fs::path& dir)
    {
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());

        loadEmptyNavmesh(manager, settings, dir);
        manager.setPlayModeActive(playMode);

        manager.markTileDirty(3, 4);

        RebuildResult result;
        result.bakeCompleted = pumpDirtyTileBake(manager);
        result.addedTiles = provider.addedTiles;
        result.wroteToDisk = fs::exists(dir / "tile_3_4.vfNavTile");

        if (!result.bakeCompleted)
            manager.clear();

        return result;
    }
}

TEST_SUITE("NavmeshPlayIsolation")
{
    TEST_CASE("play-mode tile rebuild stays in-memory and does not touch disk")
    {
        TempDir dir("vf_test_nav_play_isolation_play");

        RebuildResult result = rebuildDirtyTileWritesToDisk(/*playMode=*/true, dir.path);

        REQUIRE(result.bakeCompleted);
        CHECK_FALSE(result.wroteToDisk); // VK-1422: no .vfNavTile written during play
        CHECK(result.addedTiles == 1);   // but the rebuild still applied in memory
    }

    TEST_CASE("a tile whose ground cannot be read keeps its navmesh, in memory and on disk")
    {
        TempDir dir("vf_test_nav_play_isolation_unreadable");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        const auto triangle = makeTriangleGeometry();
        bool hasOtherGeometry = true;
        int unreadableTiles = 1;
        int looks = 0;
        services::NavmeshTileManager manager(&provider, settings,
            [&](const navigation::NavmeshTileBounds& bounds, const types::NavmeshBakeSettings& bakeSettings,
                navigation::NavmeshInputGeometry& outGeometry)
            {
                ++looks;
                if (hasOtherGeometry)
                    triangle(bounds, bakeSettings, outGeometry);
                outGeometry.unreadableTerrainTiles = unreadableTiles;
            });
        loadEmptyNavmesh(manager, settings, dir.path);

        SUBCASE("a mesh stands on it") { hasOtherGeometry = true; }
        SUBCASE("nothing else is there") { hasOtherGeometry = false; }
        manager.markTileDirty(3, 4);
        for (int frame = 0; frame < 20; ++frame)
            REQUIRE(pumpDirtyTileBake(manager));
        CHECK(looks == 1); // each look collects the whole terrain
        CHECK_FALSE(manager.bakeSingleTile(3, 4));
        CHECK_FALSE(manager.submitWorldBakeTile({3, 4}));

        CHECK(manager.getPendingBakeCount() == 0);
        CHECK(provider.addedTiles == 0);
        CHECK(provider.removedTiles == 0);
        CHECK_FALSE(fs::exists(dir.path / "tile_3_4.vfNavTile"));

        // The change is not forgotten.
        unreadableTiles = 0;
        for (int i = 0; i < 1000 && provider.addedTiles + provider.removedTiles == 0; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            REQUIRE(pumpDirtyTileBake(manager));
        }
        CHECK(provider.addedTiles == (hasOtherGeometry ? 1 : 0));
        CHECK(provider.removedTiles == (hasOtherGeometry ? 0 : 1));
    }

    TEST_CASE("a tile that streaming wants is not looked at in every frame while its ground cannot be read")
    {
        TempDir dir("vf_test_nav_play_isolation_on_demand");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        const float tileWorldSize = settings.tileSize * settings.cellSize;
        const auto triangle = makeTriangleGeometry();
        int unreadableTiles = 1;
        int looks = 0;
        services::NavmeshTileManager manager(&provider, settings,
            [&](const navigation::NavmeshTileBounds& bounds, const types::NavmeshBakeSettings& bakeSettings,
                navigation::NavmeshInputGeometry& outGeometry)
            {
                ++looks;
                triangle(bounds, bakeSettings, outGeometry);
                outGeometry.unreadableTerrainTiles = unreadableTiles;
            });
        loadEmptyNavmesh(manager, settings, dir.path);
        manager.getStreamer().setEnabled(true);
        manager.getStreamer().setProvider(&provider);
        services::StreamingSource agent;
        agent.position = glm::vec3(0.5f * tileWorldSize, 0.0f, 0.5f * tileWorldSize); // the middle of tile (0, 0)
        agent.loadRadiusSq = 1.0f;
        agent.unloadRadiusSq = 4.0f;
        manager.setInvokerSources({agent});

        const auto runFrame = [&manager]
        {
            manager.updateStreaming();
            manager.processOnDemandGeneration();
            manager.pollTileBakeCompletions();
        };
        for (int frame = 0; frame < 20; ++frame)
            runFrame();
        CHECK(looks == 1);
        CHECK(provider.addedTiles == 0);

        unreadableTiles = 0;
        for (int i = 0; i < 1000 && provider.addedTiles == 0; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            runFrame();
        }
        CHECK(provider.addedTiles == 1);
    }

    TEST_CASE("edit-mode tile rebuild persists the tile to disk (authoring unchanged)")
    {
        TempDir dir("vf_test_nav_play_isolation_edit");

        RebuildResult result = rebuildDirtyTileWritesToDisk(/*playMode=*/false, dir.path);

        REQUIRE(result.bakeCompleted);
        CHECK(result.wroteToDisk);     // edit-mode brush authoring still saves
        CHECK(result.addedTiles == 1); // and applies in memory
    }

    TEST_CASE("VK-1979: a rebuilt tile is in the index, and one with nothing left to walk on leaves it")
    {
        TempDir dir("vf_test_nav_rebuilt_index");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {{0, 0}});
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));

        manager.markTileDirty(3, 4);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK((tilesOnDisk(dir.path) == std::map<std::pair<int, int>, int>{{{0, 0}, 0xA1}, {{3, 4}, 1}}));

        SUBCASE("a wall stands on all of it")
        {
            provider.nothingToWalkOn = true;
            manager.markTileDirty(3, 4);
            REQUIRE(pumpDirtyTileBake(manager));
            CHECK(provider.removedTiles == 1);
            CHECK((tilesOnDisk(dir.path) == std::map<std::pair<int, int>, int>{{{0, 0}, 0xA1}}));
            CHECK_FALSE(fs::exists(dir.path / "tile_3_4.vfNavTile"));
        }
        SUBCASE("a wall stands on all of it, in Play")
        {
            const auto old = snapshotOf(dir.path);
            manager.setPlayModeActive(true);
            provider.nothingToWalkOn = true;
            manager.markTileDirty(3, 4);
            REQUIRE(pumpDirtyTileBake(manager));
            CHECK(manager.bakeSingleTile(0, 0));
            CHECK(provider.removedTiles == 2);
            CHECK((snapshotOf(dir.path) == old));
        }
        SUBCASE("the build fails")
        {
            const auto old = snapshotOf(dir.path);
            provider.buildFails = true;
            manager.markTileDirty(3, 4);
            REQUIRE(pumpDirtyTileBake(manager));
            CHECK_FALSE(manager.bakeSingleTile(0, 0));
            CHECK(provider.removedTiles == 0);
            CHECK((snapshotOf(dir.path) == old));
        }
    }

    TEST_CASE("VK-1979: a single tile baked in Play is not written")
    {
        TempDir dir("vf_test_nav_play_single_tile");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        loadEmptyNavmesh(manager, settings, dir.path);
        const auto old = snapshotOf(dir.path);

        manager.setPlayModeActive(true);
        CHECK(manager.bakeSingleTile(3, 4));
        manager.pollTileBakeCompletions();
        CHECK(provider.addedTiles == 1);
        CHECK((snapshotOf(dir.path) == old));

        manager.setPlayModeActive(false);
        CHECK(manager.bakeSingleTile(3, 4));
        manager.pollTileBakeCompletions();
        CHECK((tilesOnDisk(dir.path) == std::map<std::pair<int, int>, int>{{{3, 4}, 1}}));
    }

    TEST_CASE("VK-1979: a scene bake lets go of the old navmesh's files and streams nothing until it is saved")
    {
        TempDir oldDir("vf_test_nav_scene_bake_old");
        TempDir newDir("vf_test_nav_scene_bake_new");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        const float tileWorldSize = settings.tileSize * settings.cellSize;
        int looks = 0;
        const auto triangle = makeTriangleGeometry();
        services::NavmeshTileManager manager(&provider, settings,
            [&](const navigation::NavmeshTileBounds& bounds, const types::NavmeshBakeSettings& bakeSettings,
                navigation::NavmeshInputGeometry& outGeometry)
            {
                ++looks;
                triangle(bounds, bakeSettings, outGeometry);
            });
        writeNavmesh(oldDir.path, {{0, 0}, {5, 5}}, 0xA1, /*streaming=*/true);
        REQUIRE(manager.loadNavmeshTiled(oldDir.path.string(), settings));
        const auto old = snapshotOf(oldDir.path);

        services::StreamingSource agent;
        agent.loadRadiusSq = 1.0f;
        agent.unloadRadiusSq = 4.0f;
        const auto runFramesAround = [&](float tileX)
        {
            agent.position = glm::vec3((tileX + 0.5f) * tileWorldSize, 0.0f, 0.5f * tileWorldSize);
            manager.setInvokerSources({agent});
            for (int frame = 0; frame < 5; ++frame)
            {
                manager.updateStreaming();
                manager.processOnDemandGeneration();
                manager.pollTileBakeCompletions();
            }
            REQUIRE(pumpDirtyTileBake(manager));
        };

        manager.detachFiles();
        CHECK(manager.getTileCache() == nullptr);
        provider.residentTiles = {makeTile(0, 0, 0xB2), makeTile(1, 0, 0xB2)};
        provider.addedTiles = 0;

        runFramesAround(0.0f);
        runFramesAround(7.0f);
        CHECK(looks == 0);
        CHECK(provider.addedTiles == 0);

        manager.markTileDirty(5, 5);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(provider.addedTiles == 1);
        CHECK((snapshotOf(oldDir.path) == old));

        REQUIRE(manager.saveNavmeshTiled(newDir.path.string()));
        CHECK((tilesOnDisk(newDir.path) == std::map<std::pair<int, int>, int>{{{0, 0}, 0xB2}, {{1, 0}, 0xB2}}));
        CHECK((snapshotOf(oldDir.path) == old));

        looks = 0;
        runFramesAround(0.0f); // in memory since the bake
        CHECK(looks == 0);
        runFramesAround(7.0f);
        CHECK(looks == 1);
        CHECK(tilesOnDisk(newDir.path).contains({7, 0}));
    }

    TEST_CASE("VK-1979: a rebuild that is under way does not reach the navmesh that is loaded next")
    {
        TempDir oldDir("vf_test_nav_in_flight_old");
        TempDir newDir("vf_test_nav_in_flight_new");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        loadEmptyNavmesh(manager, settings, oldDir.path);
        writeNavmesh(newDir.path, {});
        const auto fresh = snapshotOf(newDir.path);

        manager.markTileDirty(3, 4);
        manager.markTileDirty(3, 5);
        manager.markTileDirty(3, 6);
        manager.processDirtyTiles(); // two of them start
        REQUIRE(manager.getPendingBakeCount() == 2);

        REQUIRE(manager.loadNavmeshTiled(newDir.path.string(), settings));
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(provider.addedTiles == 0);
        CHECK((snapshotOf(newDir.path) == fresh));
    }

    TEST_CASE("VK-1979: Save Navmesh keeps the tiles that streaming has not loaded")
    {
        TempDir dir("vf_test_nav_save_streamed");
        TempDir copy("vf_test_nav_save_streamed_copy");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {{0, 0}, {9, 9}}, 0xA1, /*streaming=*/true);
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));

        // (0, 0) was rebuilt in Play, and (4, 4) never got a file.
        provider.residentTiles = {makeTile(0, 0, 0xEE), makeTile(4, 4, 0xB2)};
        const std::map<std::pair<int, int>, int> expected{{{0, 0}, 0xA1}, {{4, 4}, 0xB2}, {{9, 9}, 0xA1}};

        REQUIRE(manager.saveNavmeshTiled(copy.path.string()));
        CHECK((tilesOnDisk(copy.path) == expected));
        CHECK(manager.getTileCache()->getDirectory() == copy.path.string());

        // From one tile set to the other, when another navmesh is saved over it.
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        REQUIRE(manager.saveNavmeshTiled(copy.path.string()));
        CHECK((tilesOnDisk(copy.path) == expected));
        CHECK(fs::exists(copy.path / "tiles_2"));
        CHECK_FALSE(fs::exists(copy.path / "tiles_1"));

        // What is rebuilt now goes to the set in use.
        manager.markTileDirty(9, 9);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(tilesOnDisk(copy.path)[{9, 9}] == 1);
    }

    TEST_CASE("VK-1979: Save Navmesh into the folder in use writes the index, and only tiles without a current file")
    {
        TempDir dir("vf_test_nav_save_in_place");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {{0, 0}, {9, 9}}, 0xA1, /*streaming=*/true);
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        const auto old = snapshotOf(dir.path);
        const auto withoutIndex = [](std::map<std::string, std::string> files)
        {
            files.erase("index.vfNavIndex");
            return files;
        };
        using Tiles = std::map<std::pair<int, int>, int>;
        const Tiles baked{{{0, 0}, 0xA1}, {{9, 9}, 0xA1}};
        provider.residentTiles = {makeTile(0, 0, 0xEE)}; // Detour has changed its bytes
        const auto save = [&] { return manager.saveNavmeshTiled((dir.path / "." / "").string()); };

        SUBCASE("nothing but the streaming is new")
        {
            manager.getStreamer().setEnabled(false);
            REQUIRE(save());
            const auto files = snapshotOf(dir.path);
            CHECK((withoutIndex(files) == withoutIndex(old)));
            CHECK((files != old));
            navigation::NavmeshTileCache cache(dir.path.string());
            navigation::NavmeshTileIndex index;
            REQUIRE(cache.loadIndex(index));
            CHECK(index.streaming.enabled == 0);
            CHECK((tilesOnDisk(dir.path) == baked));
        }
        SUBCASE("a tile never got a file")
        {
            provider.residentTiles.push_back(makeTile(4, 4, 0xB2));
            REQUIRE(save());
            CHECK((tilesOnDisk(dir.path) == Tiles{{{0, 0}, 0xA1}, {{4, 4}, 0xB2}, {{9, 9}, 0xA1}}));
        }
        SUBCASE("the file of a tile in memory is gone")
        {
            fs::remove(dir.path / "tile_0_0.vfNavTile");
            REQUIRE(save());
            CHECK((tilesOnDisk(dir.path) == Tiles{{{0, 0}, 0xEE}, {{9, 9}, 0xA1}}));
        }
        SUBCASE("the file of another tile is gone")
        {
            fs::remove(dir.path / "tile_9_9.vfNavTile");
            const auto damaged = snapshotOf(dir.path);
            manager.getStreamer().setEnabled(false);
            CHECK_FALSE(save());
            CHECK((snapshotOf(dir.path) == damaged));
        }
        SUBCASE("the write of an edited tile failed")
        {
            const fs::path file = dir.path / "tile_0_0.vfNavTile";
            fs::rename(file, dir.path / "aside");
            fs::create_directories(file / "in the way");
            manager.markTileDirty(0, 0);
            REQUIRE(pumpDirtyTileBake(manager));
            CHECK(provider.addedTiles == 1);
            CHECK(manager.getDirtyTiles().size() == 1); // tried again later
            CHECK_FALSE(save());

            fs::remove_all(file);
            fs::rename(dir.path / "aside", file);
            CHECK((tilesOnDisk(dir.path) == baked));

            TempDir other("vf_test_nav_save_outdated");
            const Tiles current{{{0, 0}, 0xEE}, {{9, 9}, 0xA1}};
            SUBCASE("saved into its folder")
            {
                REQUIRE(save());
                CHECK((tilesOnDisk(dir.path) == current));
            }
            SUBCASE("saved into another folder")
            {
                REQUIRE(manager.saveNavmeshTiled(other.path.string()));
                CHECK((tilesOnDisk(other.path) == current));
            }
            SUBCASE("and the new tile is not in memory any more")
            {
                provider.residentTiles.clear();
                CHECK_FALSE(save());
                CHECK_FALSE(manager.saveNavmeshTiled(other.path.string()));
                CHECK((tilesOnDisk(dir.path) == baked));
            }
        }
        SUBCASE("in Play, with tiles of Play")
        {
            manager.setPlayModeActive(true);
            manager.markTileDirty(4, 4);
            REQUIRE(pumpDirtyTileBake(manager));
            provider.residentTiles.push_back(makeTile(4, 4, 1));
            REQUIRE(save());
            CHECK((tilesOnDisk(dir.path) == baked));
        }
        CHECK_FALSE(fs::exists(dir.path / "tiles_1"));
    }

    TEST_CASE("VK-1979: a Save into another folder that fails halfway makes no old file a current one")
    {
        TempDir dir("vf_test_nav_save_halfway");
        TempDir other("vf_test_nav_save_halfway_other");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        const auto triangle = makeTriangleGeometry();
        bool breaksOther = false;
        services::NavmeshTileManager manager(&provider, settings,
            [&](const navigation::NavmeshTileBounds& bounds, const types::NavmeshBakeSettings& bakeSettings,
                navigation::NavmeshInputGeometry& outGeometry)
            {
                if (breaksOther)
                    fs::create_directories(other.path / "tiles_1" / "tile_4_4.vfNavTile" / "in the way");
                triangle(bounds, bakeSettings, outGeometry);
            });
        writeNavmesh(dir.path, {{0, 0}});
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        const fs::path file = dir.path / "tile_0_0.vfNavTile";
        fs::rename(file, dir.path / "aside");
        fs::create_directories(file / "in the way");
        manager.markTileDirty(0, 0);
        REQUIRE(pumpDirtyTileBake(manager)); // its write fails
        fs::remove_all(file);
        fs::rename(dir.path / "aside", file);

        provider.residentTiles = {makeTile(0, 0, 0xEE), makeTile(4, 4, 0xB2)};
        settings.lodConfig.lodCount = 2; // so that a save asks for geometry between the two tiles
        breaksOther = true;
        CHECK_FALSE(manager.saveNavmeshTiled(other.path.string()));
        breaksOther = false;
        REQUIRE(manager.saveNavmeshTiled(dir.path.string()));
        CHECK((tilesOnDisk(dir.path) == std::map<std::pair<int, int>, int>{{{0, 0}, 0xEE}, {{4, 4}, 0xB2}}));
    }

    TEST_CASE("VK-1979: a navmesh without files is not saved in Play")
    {
        TempDir dir("vf_test_nav_save_in_play");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        provider.residentTiles = {makeTile(0, 0, 0xB2)};
        manager.setPlayModeActive(true);
        CHECK_FALSE(manager.saveNavmeshTiled(dir.path.string()));

        SUBCASE("Play built nothing") { manager.setPlayModeActive(false); }
        SUBCASE("Play built a tile")
        {
            manager.markTileDirty(0, 0);
            REQUIRE(pumpDirtyTileBake(manager));
            manager.setPlayModeActive(false);
            CHECK_FALSE(manager.saveNavmeshTiled(dir.path.string())); // it still has the ground of Play
            CHECK(snapshotOf(dir.path).empty());
            REQUIRE(pumpDirtyTileBake(manager));
        }
        SUBCASE("Play started a tile, which is ready after Stop")
        {
            {
                const JobSystemScope jobSystem;
                provider.holdBuilds = true;
                manager.markTileDirty(0, 0);
                manager.processDirtyTiles();
                manager.setPlayModeActive(false);
                provider.holdBuilds = false;
                CHECK(manager.getDirtyTiles().empty());
                CHECK(waitUntil([&]
                {
                    manager.pollTileBakeCompletions();
                    return manager.getPendingBakeCount() == 0;
                }));
                CHECK(manager.getDirtyTiles().size() == 1);
                CHECK_FALSE(manager.saveNavmeshTiled(dir.path.string()));
            }
            REQUIRE(pumpDirtyTileBake(manager));
        }
        CHECK(manager.saveNavmeshTiled(dir.path.string()));
        CHECK((tilesOnDisk(dir.path) == std::map<std::pair<int, int>, int>{{{0, 0}, 0xB2}}));
    }

    TEST_CASE("VK-1979: a generated tile that is not to be saved is not taken for one of Play")
    {
        TempDir dir("vf_test_nav_generated_unsaved");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {}, 0xA1, /*streaming=*/true);
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        manager.setSaveOnDemandToCache(false);
        const float middle = 0.5f * settings.tileSize * settings.cellSize; // of tile (0, 0)
        manager.setInvokerSources({{glm::vec3{middle, 0.0f, middle}, 1.0f, 4.0f}});
        manager.updateStreaming();
        manager.processOnDemandGeneration();
        manager.pollTileBakeCompletions();
        CHECK(provider.addedTiles == 1);
        CHECK(manager.getDirtyTiles().empty());
        CHECK(tilesOnDisk(dir.path).empty());
    }

    TEST_CASE("VK-1979: a tile that is baked or edited gets its coarse versions")
    {
        TempDir dir("vf_test_nav_coarse");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        settings.lodConfig.lodCount = 3;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        provider.residentTiles = {makeTile(0, 0, 0xB2), makeTile(1, 0, 0xB2)};
        REQUIRE(manager.saveNavmeshTiled(dir.path.string())); // after a scene bake
        const auto coarseVersions = [&dir](int x)
        {
            navigation::NavmeshTileCache cache(dir.path.string());
            navigation::NavmeshTileIndex index;
            REQUIRE(cache.loadIndex(index));
            int count = 0;
            for (const uint8_t lod : {1, 2})
            {
                navigation::NavmeshTileData tile;
                count += cache.loadTile(navigation::NavmeshTileLodKey{x, 0, lod}, tile) && tile.lod == lod ? 1 : 0;
            }
            return count;
        };
        CHECK(coarseVersions(0) == 2);
        CHECK(coarseVersions(1) == 2);

        SUBCASE("an edit") { manager.markTileDirty(0, 0); }
        SUBCASE("a bake of this tile")
        {
            fs::remove(dir.path / "tiles_1" / "tile_0_0_lod1.vfNavTile");
            REQUIRE(manager.bakeSingleTile(0, 0));
        }
        SUBCASE("a world bake")
        {
            REQUIRE(manager.beginWorldBake(settings, dir.path.string()));
            for (int x : {0, 1})
                REQUIRE(manager.submitWorldBakeTile({x, 0}));
            REQUIRE(pumpDirtyTileBake(manager));
            CHECK(manager.commitWorldBake().empty());
            manager.endWorldBake();
        }
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(coarseVersions(0) == 2);
        CHECK(coarseVersions(1) == 2);

        // Play writes none and builds none.
        const int buildsBefore = provider.builds;
        const auto files = snapshotOf(dir.path);
        manager.setPlayModeActive(true);
        manager.markTileDirty(0, 0);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(provider.builds == buildsBefore + 1);
        CHECK((snapshotOf(dir.path) == files));
    }

    TEST_CASE("VK-1979: edits that wait for their rebuild are still waiting after Play and Stop")
    {
        TempDir dir("vf_test_nav_edit_waits");
        TempDir other("vf_test_nav_edit_waits_other");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {{0, 0}});
        writeNavmesh(other.path, {{0, 0}});
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        manager.setAreaLoadedCheck([](const navigation::NavmeshTileBounds&) { return false; }); // World mode
        manager.markTileDirty(0, 0);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(manager.getDirtyTiles().size() == 1);

        manager.setPlayModeActive(true);
        REQUIRE(pumpDirtyTileBake(manager));
        SUBCASE("Stop loads the navmesh again")
        {
            REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
            manager.setPlayModeActive(false);
            CHECK(manager.getDirtyTiles().size() == 1);
        }
        SUBCASE("another navmesh is in use after Stop")
        {
            REQUIRE(manager.loadNavmeshTiled(other.path.string(), settings));
            manager.setPlayModeActive(false);
            CHECK(manager.getDirtyTiles().empty());
        }
    }

    TEST_CASE("VK-1979: a tile that changes while it is built is built again after that")
    {
        const JobSystemScope jobSystem;
        TempDir dir("vf_test_nav_built_twice");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        struct ReleasedBuilds
        {
            std::atomic<bool>& hold;
            ~ReleasedBuilds() { hold = false; }
        } released{provider.holdBuilds};
        loadEmptyNavmesh(manager, settings, dir.path);

        provider.holdBuilds = true;
        manager.markTileDirty(0, 0);
        manager.processDirtyTiles();
        REQUIRE(manager.getPendingBakeCount() == 1);
        manager.markTileDirty(0, 0); // the second build could end before the first
        manager.processDirtyTiles();
        CHECK(manager.getPendingBakeCount() == 1);
        CHECK(manager.getDirtyTiles().size() == 1);

        SUBCASE("in the editor") {}
        SUBCASE("while Play starts, and Stop loads the navmesh again")
        {
            manager.processDirtyTiles();
            manager.setPlayModeActive(true);
            provider.holdBuilds = false;
            REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
            manager.setPlayModeActive(false);
            CHECK(manager.getDirtyTiles().size() == 1);
        }
        provider.holdBuilds = false;
        CHECK(waitUntil([&]
        {
            manager.processDirtyTiles();
            manager.pollTileBakeCompletions();
            return manager.getDirtyTiles().empty() && manager.getPendingBakeCount() == 0;
        }));
        CHECK(provider.builds == 2);
        CHECK(tilesOnDisk(dir.path).contains({0, 0}));
    }

    TEST_CASE("VK-1979: a rebuild that runs when Play starts is not lost when Stop loads the navmesh again")
    {
        const JobSystemScope jobSystem;
        TempDir dir("vf_test_nav_rebuild_then_play");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        loadEmptyNavmesh(manager, settings, dir.path);
        provider.holdBuilds = true;
        manager.markTileDirty(0, 0);
        manager.processDirtyTiles();
        const bool isRunning = manager.getPendingBakeCount() == 1 && manager.getDirtyTiles().empty();
        manager.setPlayModeActive(true);
        provider.holdBuilds = false;
        CHECK(isRunning);
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        CHECK(manager.getDirtyTiles().empty());
        manager.setPlayModeActive(false);
        CHECK(manager.getDirtyTiles().size() == 1);
    }

    TEST_CASE("VK-1979: Save Navmesh that fails keeps the old one and says so")
    {
        TempDir dir("vf_test_nav_save_fails");
        TempDir target("vf_test_nav_save_fails_target");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        writeNavmesh(dir.path, {{0, 0}, {9, 9}});
        REQUIRE(manager.loadNavmeshTiled(dir.path.string(), settings));
        const auto* cache = manager.getTileCache();

        SUBCASE("a tile of it cannot be read")
        {
            fs::resize_file(dir.path / "tile_9_9.vfNavTile", 5);
        }
        SUBCASE("a folder is in the way of its files")
        {
            fs::create_directories(target.path / "tiles_1" / "tile_0_0.vfNavTile" / "in the way");
        }
        SUBCASE("a world bake is running")
        {
            REQUIRE(manager.beginWorldBake(settings, dir.path.string()));
        }
        writeNavmesh(target.path, {{5, 5}});
        const auto old = snapshotOf(dir.path);
        const auto oldTarget = snapshotOf(target.path);
        CHECK_FALSE(manager.saveNavmeshTiled(target.path.string()));
        CHECK((snapshotOf(dir.path) == old));
        CHECK((snapshotOf(target.path) == oldTarget));
        CHECK(manager.getTileCache() == cache);
    }

    TEST_CASE("VK-1979: a changed tile waits until the sectors on it are loaded, and holds up no other tile")
    {
        TempDir dir("vf_test_nav_area_loaded");
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        int looks = 0;
        const auto triangle = makeTriangleGeometry();
        services::NavmeshTileManager manager(&provider, settings,
            [&](const navigation::NavmeshTileBounds& bounds, const types::NavmeshBakeSettings& bakeSettings,
                navigation::NavmeshInputGeometry& outGeometry)
            {
                ++looks;
                triangle(bounds, bakeSettings, outGeometry);
            });
        loadEmptyNavmesh(manager, settings, dir.path);
        manager.setAreaLoadedCheck([](const navigation::NavmeshTileBounds& bounds) { return bounds.min.x < -100.0f; });

        constexpr int waitingTiles = 100;
        for (int z = 0; z < waitingTiles; ++z)
            manager.markTileDirty(3, z);
        for (int frame = 0; frame < waitingTiles; ++frame)
            REQUIRE(pumpDirtyTileBake(manager));
        CHECK_FALSE(manager.bakeSingleTile(3, 0));
        CHECK(looks == 0);
        CHECK(provider.addedTiles + provider.removedTiles == 0);
        CHECK(manager.getDirtyTiles().size() == waitingTiles);

        // All of them are due again, and a tile that can be rebuilt comes first.
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        manager.markTileDirty(-20, 0);
        REQUIRE(pumpDirtyTileBake(manager));
        CHECK(provider.addedTiles == 1);

        manager.setAreaLoadedCheck([](const navigation::NavmeshTileBounds&) { return true; });
        for (int i = 0; i < 1000 && !manager.getDirtyTiles().empty(); ++i)
        {
            REQUIRE(pumpDirtyTileBake(manager));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(provider.addedTiles == 1 + waitingTiles);
    }

    TEST_CASE("VK-1979: a change near the edge of a tile also changes the next one")
    {
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        const float size = settings.tileSize * settings.cellSize;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());
        const auto marked = [&manager](const glm::vec3& boundsMin, const glm::vec3& boundsMax)
        {
            manager.clear();
            manager.markAreaDirty(boundsMin, boundsMax);
            std::map<std::pair<int, int>, int> tiles;
            for (const auto& coord : manager.getDirtyTiles())
                tiles[{coord.x, coord.z}] = 0;
            return tiles;
        };
        using Tiles = std::map<std::pair<int, int>, int>;

        const glm::vec3 middle(0.5f * size, 0.0f, 0.5f * size);
        CHECK((marked(middle - 1.0f, middle + 1.0f) == Tiles{{{0, 0}, 0}}));
        // The walkable area keeps the agent's radius away from a wall, also from one in the next tile.
        const glm::vec3 nearEdge(size - 0.5f * settings.agentRadius, 0.0f, 0.5f * size);
        CHECK((marked(nearEdge - 0.01f, nearEdge + 0.01f) == Tiles{{{0, 0}, 0}, {{1, 0}, 0}}));
        CHECK((marked({-0.6f * size, 0.0f, middle.z}, {0.5f * size, 0.0f, middle.z}) == Tiles{{{-1, 0}, 0}, {{0, 0}, 0}}));

        const float nan = std::numeric_limits<float>::quiet_NaN();
        CHECK(marked(glm::vec3(nan), glm::vec3(1.0f)).empty());
        CHECK(marked(glm::vec3(0.0f), glm::vec3(std::numeric_limits<float>::infinity())).empty());
    }
}
