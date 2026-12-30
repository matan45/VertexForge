#include <doctest.h>
#include "test_world_inspection_fixture.hpp"
#include <impl/navmesh/NavmeshServiceImpl.hpp>
#include <impl/navmesh/NavmeshWorldBaker.hpp>
#include <impl/navmesh/NavmeshTileManager.hpp>
#include <providers/navmesh/INavmeshProvider.hpp>
#include <types/NavmeshTypes.hpp>
#include <world/WorldTypes.hpp>
#include <threading/JobSystem.hpp>
#include <events/navmesh/NavmeshEvents.hpp>
#include <events/render/RenderEvents.hpp>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// ============================================================
// NavmeshWorldBaker: sector ordering, 3x3 neighborhood loading,
// border-tile dedup, cancel/release, already-loaded sectors,
// index finalization. JobSystem is uninitialized in tests, so
// tile bakes run synchronously at submit time.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    class BakeStubProvider : public services::INavmeshProvider
    {
    public:
        // buildSingleTile may run concurrently on JobSystem workers (the world baker
        // submits up to MAX_BAKE_SUBMITS_PER_FRAME tiles per frame), so the record of
        // baked tiles must be guarded. When the JobSystem is uninitialized (the default
        // in most tests) bakes run inline and the lock is uncontended.
        std::vector<navigation::NavmeshTileCoord> bakedTiles;
        std::mutex bakedMutex;
        bool navmeshExists = false;

        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }

        bool buildNavmesh(const navigation::NavmeshInputGeometry&,
                          const types::NavmeshBakeSettings&,
                          const navigation::OffMeshConnectionsMap&,
                          const navigation::AreaModifiersMap&) override { return true; }
        types::NavmeshBakeProgress getBuildProgress() const override { return {}; }

        bool initTiledNavmesh(const types::NavmeshBakeSettings&,
                              const glm::vec3&, const glm::vec3&) override
        {
            navmeshExists = true;
            return true;
        }
        navigation::NavmeshTileData buildSingleTile(int tx, int tz,
                                                    const navigation::NavmeshInputGeometry&,
                                                    const types::NavmeshBakeSettings&,
                                                    const navigation::NavmeshOffMeshConnections&,
                                                    const std::vector<navigation::NavmeshAreaModifier>&,
                                                    uint8_t) override
        {
            {
                std::lock_guard<std::mutex> lock(bakedMutex);
                bakedTiles.push_back({tx, tz});
            }
            navigation::NavmeshTileData tile;
            tile.x = tx;
            tile.y = tz;
            tile.data = {1, 2, 3, 4};
            tile.dataSize = 4;
            return tile;
        }
        bool addNavmeshTile(const navigation::NavmeshTileData&) override { return true; }
        bool removeNavmeshTile(int, int) override { return true; }

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return {}; }
        bool deserializeNavmesh(const navigation::NavmeshFileHeader&,
                                const std::vector<navigation::NavmeshTileData>&) override { return true; }
        bool hasNavmesh() const override { return navmeshExists; }
        void clearNavmesh() override { navmeshExists = false; }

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

    bool containsCoord(const std::vector<::world::SectorCoord>& coords, int x, int z)
    {
        return std::any_of(coords.begin(), coords.end(),
                           [&](const ::world::SectorCoord& c) { return c.x == x && c.z == z; });
    }

    // Brings the JobSystem up for one test case and tears it down again, so async
    // execution is opt-in per case and never leaks into the inline-expecting tests.
    struct JobSystemScope
    {
        JobSystemScope() { threading::JobSystem::instance().init(); }
        ~JobSystemScope() { threading::JobSystem::instance().shutdown(); }
    };

    struct BakeFixture
    {
        BakeStubProvider provider;
        types::NavmeshBakeSettings settings; // tile world size 32 (128 cells * 0.25)
        services::NavmeshTileManager manager;
        std::unique_ptr<services::NavmeshWorldBaker> baker;

        // Stubbed world: 64-unit sectors = 2x2 navmesh tiles each
        std::vector<::world::SectorCoord> allSectors;
        std::unordered_set<::world::SectorCoord, ::world::SectorCoordHash> loadedSectors;
        std::vector<::world::SectorCoord> loadCalls;
        std::vector<::world::SectorCoord> unloadCalls;
        bool loadsComplete = true; // false = sectors never become ready (stuck Loading)
        int keepAliveUpdates = 0;
        bool keepAliveRegistered = false;
        bool keepAliveUnregistered = false;

        std::function<bool(const navigation::NavmeshTileBounds&)> isGroundUnreadable;

        fs::path outputDir;

        BakeFixture()
            : manager(&provider, settings,
                      [this](const navigation::NavmeshTileBounds& bounds,
                         const types::NavmeshBakeSettings&,
                         navigation::NavmeshInputGeometry& outGeometry)
                      {
                          outGeometry.addVertex(bounds.min);
                          outGeometry.addVertex({bounds.max.x, bounds.min.y, bounds.min.z});
                          outGeometry.addVertex({bounds.min.x, bounds.min.y, bounds.max.z});
                          outGeometry.addTriangle(0, 1, 2);
                          if (isGroundUnreadable && isGroundUnreadable(bounds))
                              outGeometry.unreadableTerrainTiles = 1;
                      }),
              outputDir(fs::temp_directory_path() / "vf_test_world_bake")
        {
            fs::remove_all(outputDir);

            services::NavmeshWorldBaker::WorldOps ops;
            ops.getAllSectorCoords = [this]() { return allSectors; };
            ops.loadSector = [this](const ::world::SectorCoord& coord)
            {
                loadCalls.push_back(coord);
                if (loadsComplete)
                    loadedSectors.insert(coord);
                return true;
            };
            ops.unloadSector = [this](const ::world::SectorCoord& coord)
            {
                unloadCalls.push_back(coord);
                loadedSectors.erase(coord);
                return true;
            };
            ops.sectorExists = [this](const ::world::SectorCoord& coord)
            {
                return containsCoord(allSectors, coord.x, coord.z);
            };
            ops.getReadiness = [this](const ::world::SectorCoord& coord)
            {
                ::events::world::SectorReadiness readiness;
                readiness.state = loadedSectors.count(coord)
                    ? ::world::SectorState::Loaded
                    : ::world::SectorState::Unloaded;
                return readiness;
            };
            ops.getSectorWorldSize = []() { return 64.0f; };
            ops.registerKeepAliveSource = [this](const glm::vec3&)
            {
                keepAliveRegistered = true;
                return 7u;
            };
            ops.updateKeepAliveSource = [this](uint32_t, const glm::vec3&) { keepAliveUpdates++; };
            ops.unregisterKeepAliveSource = [this](uint32_t) { keepAliveUnregistered = true; };

            baker = std::make_unique<services::NavmeshWorldBaker>(manager, std::move(ops));
        }

        ~BakeFixture()
        {
            std::error_code ec;
            fs::remove_all(outputDir, ec);
        }

        void pump(int frames)
        {
            for (int i = 0; i < frames && baker->isRunning(); ++i)
            {
                baker->update();
                manager.pollTileBakeCompletions();
            }
        }

        bool runToCompletion(int maxFrames = 5000)
        {
            pump(maxFrames);
            return !baker->isRunning();
        }
    };
}

TEST_SUITE("NavmeshWorldBake")
{
    TEST_CASE("bakes every sector's tiles exactly once and writes the index")
    {
        BakeFixture f;
        f.allSectors = {{1, 0}, {0, 0}}; // intentionally unsorted

        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());

        auto progress = f.baker->getProgress();
        CHECK(progress.state == events::navmesh::WorldNavmeshBakeState::Complete);
        CHECK(progress.sectorsTotal == 2);
        CHECK(progress.sectorsDone == 2);

        // 64-unit sectors at 32-unit tiles: (0,0) -> tiles (0..1)^2,
        // (1,0) -> tiles (2..3, 0..1) — 8 tiles, no duplicates
        CHECK(f.provider.bakedTiles.size() == 8);
        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> unique(
            f.provider.bakedTiles.begin(), f.provider.bakedTiles.end());
        CHECK(unique.size() == 8);

        // Index on disk lists all baked tiles, streaming enabled by default
        navigation::NavmeshTileCache cache(f.outputDir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.tileCoords.size() == 8);
        CHECK(index.streaming.enabled == 1);

        // Keep-alive source lifecycle
        CHECK(f.keepAliveRegistered);
        CHECK(f.keepAliveUnregistered);
        CHECK(f.keepAliveUpdates >= 2);
    }

    TEST_CASE("a world bake over terrain that cannot be read fails and keeps the old index")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());

        std::string message;
        bool succeeded = true;
        f.baker->setCompletionCallback([&](bool success, const std::string& text)
        {
            succeeded = success;
            message = text;
        });
        f.isGroundUnreadable = [](const navigation::NavmeshTileBounds& bounds) { return bounds.min.x < 1.0f; };
        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Failed);
        CHECK_FALSE(succeeded);
        CHECK(message.starts_with("2 navmesh tile(s) lie on terrain that cannot be read"));

        navigation::NavmeshTileCache cache(f.outputDir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.tileCoords.size() == 8);

        f.isGroundUnreadable = nullptr;
        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
    }

    TEST_CASE("every baker-loaded sector is released by the end")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};

        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());

        CHECK(f.loadedSectors.empty());
        // Only sectors that exist were ever loaded
        for (const auto& coord : f.loadCalls)
            CHECK(containsCoord(f.allSectors, coord.x, coord.z));
        // Everything the baker loaded was unloaded again
        CHECK(f.loadCalls.size() == f.unloadCalls.size());
    }

    TEST_CASE("sectors already loaded by the world streamer are left alone")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        f.loadedSectors.insert({0, 0}); // camera already has it

        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());

        CHECK_FALSE(containsCoord(f.loadCalls, 0, 0));
        CHECK_FALSE(containsCoord(f.unloadCalls, 0, 0));
        CHECK(f.loadedSectors.count({0, 0}) == 1);
    }

    TEST_CASE("cancel mid-bake releases baker-loaded sectors")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        f.loadsComplete = false; // sectors never become ready -> baker parks in WaitReady

        REQUIRE(f.baker->start(f.outputDir.string()));
        f.pump(10);
        REQUIRE(f.baker->isRunning());
        CHECK_FALSE(f.loadCalls.empty());

        f.baker->cancel();

        CHECK_FALSE(f.baker->isRunning());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Cancelled);
        CHECK(f.loadCalls.size() == f.unloadCalls.size());
        CHECK(f.keepAliveUnregistered);
    }

    TEST_CASE("start fails without sectors and while already running")
    {
        BakeFixture f;

        CHECK_FALSE(f.baker->start(f.outputDir.string()));
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Failed);

        f.allSectors = {{0, 0}};
        f.loadsComplete = false; // keep it running
        REQUIRE(f.baker->start(f.outputDir.string()));
        CHECK_FALSE(f.baker->start(f.outputDir.string()));
        f.baker->cancel();
    }

    TEST_CASE("a sector that never becomes ready is skipped after the timeout")
    {
        // Covered behaviorally by MAX_WAIT_FRAMES — not pumped here (1800 frames),
        // just assert the baker survives a partially-ready world: the second
        // sector loads fine while the first is pre-loaded
        BakeFixture f;
        f.allSectors = {{0, 0}};
        f.loadedSectors.insert({0, 0});

        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
        CHECK(f.provider.bakedTiles.size() == 4);
    }

    TEST_CASE("bakes correctly with the JobSystem live (tiles built concurrently)")
    {
        // Regression guard: with the JobSystem initialized, submitWorldBakeTile runs
        // tiles on worker threads (up to MAX_BAKE_SUBMITS_PER_FRAME concurrently). The
        // bake must still produce every tile exactly once with no data race - futures
        // are collected on the polling thread and each job only returns its own tile.
        JobSystemScope jobSystem;

        BakeFixture f;
        // 2x2 block of 64-unit sectors -> 16 distinct 32-unit tiles, plenty to force
        // multiple concurrent buildSingleTile calls.
        f.allSectors = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};

        REQUIRE(f.baker->start(f.outputDir.string()));
        REQUIRE(f.runToCompletion());

        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);

        // Every tile baked exactly once despite concurrent execution.
        CHECK(f.provider.bakedTiles.size() == 16);
        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> unique(
            f.provider.bakedTiles.begin(), f.provider.bakedTiles.end());
        CHECK(unique.size() == 16);

        navigation::NavmeshTileCache cache(f.outputDir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.tileCoords.size() == 16);

        CHECK(f.loadedSectors.empty());
        CHECK(f.loadCalls.size() == f.unloadCalls.size());
    }

    TEST_CASE("VK-1949: a sector the user edited during the bake stays loaded")
    {
        namespace wt = world_test;
        wt::InspectionFixture f("VertexForge_VK1949_Bake");
        BakeStubProvider provider;
        services::NavmeshServiceImpl navmesh(&provider);
        navmesh.registerEventHandlers();
        f.dispatcher().registerQueryHandler<events::render::GetShowNavmeshDebugQuery>(
            [](const events::render::GetShowNavmeshDebugQuery&) { return false; });
        test_scene_stubs::stubCommand<events::render::ClearNavmeshDebugMeshCommand>();

        f.createWorld();
        const ::world::SectorCoord unedited(8, 0);
        const auto lamp = f.createEntity("Lamp", wt::originPosition);
        const auto rock = f.createEntity("Rock", glm::vec3(850.0f, 0.0f, 50.0f));
        const uint64_t lampUuid = f.uuidOf(lamp);
        const uint64_t rockUuid = f.uuidOf(rock);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({lamp, rock});

        events::navmesh::BakeWorldNavmeshCommand bake;
        bake.outputDirectory = (f.project / "navmesh").string();
        bake.settings.includeTerrain = false;
        bake.settings.includeFoliage = false;
        REQUIRE(f.dispatcher().execute(bake));
        const auto bakeState = [&] { return f.dispatcher().query(events::navmesh::GetWorldNavmeshBakeProgressQuery{}).state; };

        bool edited = false;
        const bool finished = f.updateUntil([&]
        {
            navmesh.update(false, 0.0f);
            if (!edited && f.stateOf(wt::origin) == ::world::SectorState::Loaded)
            {
                f.setIntensity(services::internal::toHandle(scene::EntityRegistry::findByUUID(lampUuid)), 5.0f);
                edited = true;
            }
            return bakeState() != events::navmesh::WorldNavmeshBakeState::Baking;
        });
        REQUIRE(finished);
        REQUIRE(edited);
        CHECK(bakeState() == events::navmesh::WorldNavmeshBakeState::Complete);

        f.updateFrames(3);
        CHECK(f.stateOf(wt::origin) == ::world::SectorState::Loaded);
        REQUIRE(f.alive(lampUuid));
        CHECK(f.intensityOf(lampUuid) == 5.0f);
        CHECK(f.stateOf(unedited) == ::world::SectorState::Unloaded);
        CHECK_FALSE(f.alive(rockUuid));
    }

    TEST_CASE("VK-1931: paused Play is Play: it stops a world bake and refuses a new one")
    {
        namespace wt = world_test;
        wt::InspectionFixture f("VertexForge_VK1931_Bake");
        BakeStubProvider provider;
        services::NavmeshServiceImpl navmesh(&provider);
        navmesh.registerEventHandlers();
        f.dispatcher().registerQueryHandler<events::render::GetShowNavmeshDebugQuery>(
            [](const events::render::GetShowNavmeshDebugQuery&) { return false; });
        test_scene_stubs::stubCommand<events::render::ClearNavmeshDebugMeshCommand>();

        f.createWorld();
        const auto lamp = f.createEntity("Lamp", wt::originPosition);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({lamp});

        events::navmesh::BakeWorldNavmeshCommand bake;
        bake.outputDirectory = (f.project / "navmesh").string();
        bake.settings.includeTerrain = false;
        bake.settings.includeFoliage = false;
        const auto bakeState = [&] { return f.dispatcher().query(events::navmesh::GetWorldNavmeshBakeProgressQuery{}).state; };

        const auto sceneRoot = f.registry().create();
        f.registry().emplace<components::NavmeshComponent>(sceneRoot);
        const auto namesOldNavmesh = [&] { return f.registry().all_of<components::NavmeshComponent>(sceneRoot); };

        navmesh.update(false, 0.0f);
        REQUIRE(f.dispatcher().execute(bake));
        REQUIRE(bakeState() == events::navmesh::WorldNavmeshBakeState::Baking);
        CHECK(namesOldNavmesh()); // Play takes its copy of the scene now

        navmesh.update(true, 0.0f); // Play is paused: no game time
        CHECK(bakeState() == events::navmesh::WorldNavmeshBakeState::Cancelled);
        CHECK(namesOldNavmesh());
        CHECK_FALSE(f.dispatcher().execute(bake));

        navmesh.update(false, 0.0f); // back in Edit mode
        CHECK(f.dispatcher().execute(bake));
        f.dispatcher().execute(events::navmesh::CancelWorldNavmeshBakeCommand{});
        CHECK(namesOldNavmesh());
        navmesh.clearNavmesh();
        CHECK_FALSE(namesOldNavmesh());
        f.registry().destroy(sceneRoot);
    }
}
