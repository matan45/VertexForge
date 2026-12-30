#include <doctest.h>
#include <impl/navmesh/NavmeshTileManager.hpp>
#include <providers/navmesh/INavmeshProvider.hpp>
#include <types/NavmeshTypes.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

// ============================================================
// VK-1422: runtime navmesh tile rebuilds (obstacle carving,
// on-demand streaming) must stay in-memory during play and must
// NOT write back to the authored .vfNavTile assets. The dirty-tile
// rebuild still applies in memory (addNavmeshTile) either way.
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
            navigation::NavmeshTileData tile;
            tile.x = tx;
            tile.y = tz;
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

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return {}; }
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

    // Rebuilds tile (3,4) through the dirty-tile path and reports whether the
    // tile file landed on disk. The tile is applied in-memory regardless.
    RebuildResult rebuildDirtyTileWritesToDisk(bool playMode, const fs::path& dir)
    {
        CountingProvider provider;
        types::NavmeshBakeSettings settings;
        services::NavmeshTileManager manager(&provider, settings, makeTriangleGeometry());

        manager.prepareTileCache(dir.string());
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
        manager.prepareTileCache(dir.path.string());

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
        manager.prepareTileCache(dir.path.string());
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
}
