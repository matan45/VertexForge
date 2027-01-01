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
#include <events/terrain/BrushEvents.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// ============================================================
// NavmeshWorldBaker: sector ordering, 3x3 neighborhood loading,
// border-tile dedup, cancel/release, already-loaded sectors,
// and the swap from the old navmesh to the new one. JobSystem is uninitialized in tests, so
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
        std::atomic<size_t> builtLinks{0};
        int addedTiles = 0;
        int clears = 0;
        bool initSucceeds = true;
        std::optional<navigation::NavmeshTileCoord> throwingTile;
        bool allTilesThrow = false;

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
            navmeshExists = initSucceeds;
            return initSucceeds;
        }
        navigation::NavmeshTileData buildSingleTile(int tx, int tz,
                                                    const navigation::NavmeshInputGeometry&,
                                                    const types::NavmeshBakeSettings&,
                                                    const navigation::NavmeshOffMeshConnections& links,
                                                    const std::vector<navigation::NavmeshAreaModifier>&,
                                                    uint8_t) override
        {
            builtLinks += links.connections.size();
            {
                std::lock_guard<std::mutex> lock(bakedMutex);
                bakedTiles.push_back({tx, tz});
            }
            if (allTilesThrow || (throwingTile && throwingTile->x == tx && throwingTile->z == tz))
                throw std::runtime_error("the test breaks this tile");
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
        bool removeNavmeshTile(int, int) override { return true; }

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return {}; }
        bool deserializeNavmesh(const navigation::NavmeshFileHeader&,
                                const std::vector<navigation::NavmeshTileData>&) override { return true; }
        bool hasNavmesh() const override { return navmeshExists; }
        void clearNavmesh() override
        {
            navmeshExists = false;
            ++clears;
        }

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
        std::unordered_set<::world::SectorCoord, ::world::SectorCoordHash> loadingSectors;
        std::vector<::world::SectorCoord> loadCalls;
        std::vector<::world::SectorCoord> unloadCalls;
        bool loadsComplete = true; // false = sectors never become ready (stuck Loading)
        std::optional<::world::SectorCoord> stuckSector; // the same for one of them
        std::chrono::steady_clock::time_point time{};
        int keepAliveUpdates = 0;
        bool keepAliveRegistered = false;
        bool keepAliveUnregistered = false;

        std::function<bool(const navigation::NavmeshTileBounds&)> isGroundUnreadable;
        bool hasGeometry = true;

        fs::path outputDir;

        BakeFixture()
            : manager(&provider, settings,
                      [this](const navigation::NavmeshTileBounds& bounds,
                         const types::NavmeshBakeSettings&,
                         navigation::NavmeshInputGeometry& outGeometry)
                      {
                          if (!hasGeometry)
                              return;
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
                const bool isStuck = stuckSector && stuckSector->x == coord.x && stuckSector->z == coord.z;
                (loadsComplete && !isStuck ? loadedSectors : loadingSectors).insert(coord);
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
                readiness.state = loadedSectors.count(coord)    ? ::world::SectorState::Loaded
                                  : loadingSectors.count(coord) ? ::world::SectorState::Loading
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
            ops.now = [this] { return time; };

            baker = std::make_unique<services::NavmeshWorldBaker>(manager, std::move(ops));
        }

        ~BakeFixture()
        {
            std::error_code ec;
            fs::remove_all(outputDir, ec);
        }

        bool start() { return baker->start(outputDir.string(), settings); }

        void finishLoading()
        {
            loadedSectors.merge(loadingSectors);
            loadingSectors.clear();
        }

        // Until the bake under way has written a tile
        bool pumpUntilTileWritten()
        {
            for (int i = 0; i < 5000 && baker->isRunning(); ++i)
            {
                pump(1);
                for (const char* tileSet : {"tiles_1", "tiles_2"})
                {
                    if (fs::exists(outputDir / tileSet) && !firstSets.contains(tileSet))
                        return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        }
        std::unordered_set<std::string> firstSets; // on disk before the bake

        void pump(int frames)
        {
            for (int i = 0; i < frames && baker->isRunning(); ++i)
            {
                baker->update();
                manager.pollTileBakeCompletions();
                if (manager.getPendingBakeCount() > 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the JobSystem runs, when a test started it
            }
        }

        bool runToCompletion(int maxFrames = 5000)
        {
            pump(maxFrames);
            return !baker->isRunning();
        }
    };

    // The navmesh service over the real world service. The saved world has a lamp in sector (0, 0) and a rock in sector
    // (8, 0), each with a collider that covers the navmesh tiles of its sector. No sector is loaded.
    struct WorldBakeServiceFixture : world_test::InspectionFixture
    {
        using State = events::navmesh::WorldNavmeshBakeState;

        BakeStubProvider provider;
        services::NavmeshServiceImpl navmesh{&provider};
        uint64_t lampUuid = 0;
        uint64_t rockUuid = 0;
        std::vector<events::navmesh::WorldNavmeshBakeCompleteNotification> results;
        events::ScopedSubscription resultToken;

        static inline const ::world::SectorCoord farSector{8, 0};
        static constexpr size_t tileCount = 32; // tiles of 32 units on two sectors of 100: 4 x 4 each

        explicit WorldBakeServiceFixture(const char* directory) : InspectionFixture(directory)
        {
            navmesh.registerEventHandlers();
            dispatcher().registerQueryHandler<events::render::GetShowNavmeshDebugQuery>(
                [](const events::render::GetShowNavmeshDebugQuery&) { return false; });
            test_scene_stubs::stubCommand<events::render::ClearNavmeshDebugMeshCommand>();
            resultToken = events::ScopedSubscription(
                dispatcher().subscribe<events::navmesh::WorldNavmeshBakeCompleteNotification>(
                    [this](const events::navmesh::WorldNavmeshBakeCompleteNotification& result) { results.push_back(result); }));

            createWorld();
            const auto lamp = createEntity("Lamp", world_test::originPosition);
            const auto rock = createEntity("Rock", glm::vec3(850.0f, 0.0f, 50.0f));
            lampUuid = uuidOf(lamp);
            rockUuid = uuidOf(rock);
            registry().emplace<components::PointLightComponent>(raw(lamp));
            registry().emplace<components::ColliderComponent>(raw(lamp));
            registry().emplace<components::ColliderComponent>(raw(rock));
            updateFrames(1);
            REQUIRE(worldService.saveWorld());
            reopenWorld({lamp, rock});
        }

        fs::path navmeshDir() const { return project / "navmesh"; }

        bool startBake(float agentRadius = 0.25f)
        {
            events::navmesh::BakeWorldNavmeshCommand bake;
            bake.outputDirectory = navmeshDir().string();
            bake.settings.agentRadius = agentRadius;
            bake.settings.includeTerrain = false;
            bake.settings.includeFoliage = false;
            return dispatcher().execute(bake);
        }

        static State bakeState()
        {
            return dispatcher().query(events::navmesh::GetWorldNavmeshBakeProgressQuery{}).state;
        }

        // Edit-mode frames of both services
        bool runUntil(const std::function<bool()>& done)
        {
            return updateUntil([&]
            {
                navmesh.update(false, 0.0f);
                return done();
            });
        }
        bool runUntilBakeEnds() { return runUntil([] { return bakeState() != State::Baking; }); }
        bool runUntilLampIsLoaded()
        {
            return runUntil([this] { return stateOf(world_test::origin) == ::world::SectorState::Loaded && alive(lampUuid); });
        }
        void runFrames(int count)
        {
            for (int frame = 0; frame < count; ++frame)
            {
                updateFrames(1);
                navmesh.update(false, 0.0f);
            }
        }

        services::EntityHandle lamp() const
        {
            return services::internal::toHandle(scene::EntityRegistry::findByUUID(lampUuid));
        }

        static float bakedAgentRadius()
        {
            return dispatcher().query(events::navmesh::GetNavmeshSettingsQuery{}).agentRadius;
        }

        static std::vector<events::navmesh::NavmeshTileStatusInfo> tileStatus()
        {
            return dispatcher().query(events::navmesh::GetNavmeshTileStatusQuery{});
        }

        static int dirtyTiles()
        {
            const auto tiles = tileStatus();
            return static_cast<int>(std::ranges::count(tiles, events::navmesh::NavmeshTileStatus::Dirty,
                                                       &events::navmesh::NavmeshTileStatusInfo::status));
        }

        // The scene root's reference to a navmesh
        bool sceneNamesNavmesh()
        {
            const auto* navmeshRef = registry().try_get<components::NavmeshComponent>(sceneGraph->GetRoot().getHandle());
            return navmeshRef && navmeshRef->navmeshRef.isValid();
        }
    };
}

TEST_SUITE("NavmeshWorldBake")
{
    TEST_CASE("bakes every sector's tiles exactly once and writes the index")
    {
        BakeFixture f;
        f.allSectors = {{1, 0}, {0, 0}}; // intentionally unsorted

        REQUIRE(f.start());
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
        CHECK(index.tileSet == 1);

        // Keep-alive source lifecycle
        CHECK(f.keepAliveRegistered);
        CHECK(f.keepAliveUnregistered);
        CHECK(f.keepAliveUpdates >= 2);
    }

    TEST_CASE("a world bake over terrain that cannot be read fails and keeps the old index")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());

        std::string message;
        bool succeeded = true;
        f.baker->setCompletionCallback([&](bool success, const std::string& text, const std::string&)
        {
            succeeded = success;
            message = text;
        });
        f.isGroundUnreadable = [](const navigation::NavmeshTileBounds& bounds) { return bounds.min.x < 1.0f; };
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Failed);
        CHECK_FALSE(succeeded);
        CHECK(message.starts_with("2 navmesh tile(s) lie on terrain that cannot be read"));

        navigation::NavmeshTileCache cache(f.outputDir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.tileCoords.size() == 8);

        f.isGroundUnreadable = nullptr;
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
    }

    TEST_CASE("every baker-loaded sector is released by the end")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};

        REQUIRE(f.start());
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

        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());

        CHECK_FALSE(containsCoord(f.loadCalls, 0, 0));
        CHECK_FALSE(containsCoord(f.unloadCalls, 0, 0));
        CHECK(f.loadedSectors.count({0, 0}) == 1);
    }

    TEST_CASE("VK-1949: a cancelled bake unloads its sectors when they have finished loading")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        f.loadsComplete = false; // sectors never become ready -> baker parks in WaitReady

        REQUIRE(f.start());
        f.pump(10);
        REQUIRE(f.baker->isRunning());
        CHECK_FALSE(f.loadCalls.empty());

        f.baker->cancel();

        CHECK_FALSE(f.baker->isRunning());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Cancelled);
        CHECK(f.keepAliveUnregistered);
        f.baker->update();
        CHECK(f.unloadCalls.empty()); // the world service refuses to unload a sector that is still loading

        f.finishLoading();
        f.baker->update();
        CHECK(f.unloadCalls.size() == f.loadCalls.size());
        f.baker->update();
        CHECK(f.unloadCalls.size() == f.loadCalls.size());
    }

    TEST_CASE("VK-1949: a new bake keeps the sectors that the cancelled one was still loading")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        f.loadsComplete = false;
        REQUIRE(f.start());
        f.pump(3);
        f.baker->cancel();
        REQUIRE(f.loadCalls.size() == 2);

        REQUIRE(f.start());
        f.finishLoading();
        f.pump(4);
        REQUIRE(f.baker->isRunning());
        CHECK(f.unloadCalls.empty());
        CHECK(f.loadCalls.size() == 2);

        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
        CHECK(f.unloadCalls.size() == 2);
        CHECK(f.loadedSectors.empty());
    }

    TEST_CASE("VK-1949: a bake that Play or a closed world stops unloads nothing")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        REQUIRE(f.start());
        f.pump(3);
        REQUIRE(f.baker->isRunning());

        // The world service gives the ids of cleared streaming sources out again.
        bool sourcesAreGone = false;
        SUBCASE("the streaming sources are gone too") { sourcesAreGone = true; }
        SUBCASE("the streaming sources are still there") { sourcesAreGone = false; }
        f.baker->abandon("Play started", sourcesAreGone);

        CHECK_FALSE(f.baker->isRunning());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Cancelled);
        CHECK(f.keepAliveUnregistered == !sourcesAreGone);
        f.baker->update();
        CHECK(f.unloadCalls.empty());
    }

    TEST_CASE("VK-1949: Play does not unload the sectors of a bake that was cancelled before")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}};
        f.loadsComplete = false;
        REQUIRE(f.start());
        f.pump(3);
        f.baker->cancel();

        f.baker->abandon("Play started", true);
        f.finishLoading();
        f.baker->update();
        CHECK(f.unloadCalls.empty());
    }

    TEST_CASE("VK-1979: a bake that stops leaves the old navmesh as it was")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}, {2, 0}};
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        f.manager.endWorldBake();
        REQUIRE(f.manager.loadNavmeshTiled(f.outputDir.string(), f.settings));

        const auto old = snapshotOf(f.outputDir);
        REQUIRE(old.size() == 13); // 3 sectors of 4 tiles, and the index
        const auto* cache = f.manager.getTileCache();
        f.provider.addedTiles = 0;
        f.firstSets = {"tiles_1"};

        std::string message;
        f.baker->setCompletionCallback([&message](bool, const std::string& text, const std::string&) { message = text; });
        types::NavmeshBakeSettings otherSettings = f.settings;
        otherSettings.agentRadius = 0.5f;
        const auto startSecond = [&] { return f.baker->start(f.outputDir.string(), otherSettings); };
        using State = events::navmesh::WorldNavmeshBakeState;

        SUBCASE("the user cancels it")
        {
            REQUIRE(startSecond());
            REQUIRE(f.pumpUntilTileWritten());
            f.baker->cancel();
            CHECK(f.baker->getProgress().state == State::Cancelled);
        }
        SUBCASE("Play starts")
        {
            REQUIRE(startSecond());
            REQUIRE(f.pumpUntilTileWritten());
            f.baker->abandon("Play started", true);
            CHECK(f.baker->getProgress().state == State::Cancelled);
        }
        SUBCASE("the navmesh is cleared")
        {
            REQUIRE(startSecond());
            REQUIRE(f.pumpUntilTileWritten());
            f.baker->cancel();
            f.manager.clear();
            cache = nullptr;
        }
        SUBCASE("the ground of a tile cannot be read")
        {
            f.isGroundUnreadable = [](const navigation::NavmeshTileBounds& bounds) { return bounds.min.x > 130.0f; };
            REQUIRE(startSecond());
            REQUIRE(f.runToCompletion());
            CHECK(f.baker->getProgress().state == State::Failed);
            CHECK(message.starts_with("2 navmesh tile(s) lie on terrain that cannot be read"));
        }
        SUBCASE("a tile cannot be built")
        {
            f.provider.throwingTile = navigation::NavmeshTileCoord{2, 1};
            const size_t bakedBefore = f.provider.bakedTiles.size();
            REQUIRE(startSecond());
            REQUIRE(f.runToCompletion());
            CHECK(f.baker->getProgress().state == State::Failed);
            CHECK(message == "1 navmesh tile(s) could not be baked or saved (see the log)");
            CHECK(f.provider.bakedTiles.size() - bakedBefore == 8); // not the third sector as well
        }
        SUBCASE("a sector does not load")
        {
            f.stuckSector = ::world::SectorCoord{2, 0};
            REQUIRE(startSecond());
            f.pump(500); // no time has passed
            CHECK(f.baker->isRunning());
            f.time += std::chrono::seconds(29);
            f.pump(200);
            CHECK(f.baker->isRunning());
            f.time += std::chrono::seconds(2);
            f.pump(1);
            CHECK(f.baker->getProgress().state == State::Failed);
            CHECK(message == "Sector (2, 0) did not load (see the log)");
        }

        CHECK_FALSE(f.baker->isRunning());
        CHECK_FALSE(f.manager.isWorldBakeRunning());
        CHECK((snapshotOf(f.outputDir) == old));
        CHECK_FALSE(fs::exists(f.outputDir / "tiles_2"));
        CHECK(f.manager.getTileCache() == cache);
        CHECK(f.settings.agentRadius == doctest::Approx(0.25f));
        CHECK(f.provider.addedTiles == 0);
    }

    TEST_CASE("VK-1979: a new bake replaces the navmesh whole")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        f.manager.endWorldBake();

        f.allSectors = {{3, 0}};
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        f.manager.endWorldBake();
        const auto files = snapshotOf(f.outputDir);
        CHECK(files.size() == 5);
        for (const auto* tile : {"tile_6_0", "tile_7_0", "tile_6_1", "tile_7_1"})
            CHECK(files.contains(std::string("tiles_2/") + tile + ".vfNavTile"));

        // A sector with nothing in it any more: a navmesh without tiles is no result.
        f.provider.throwingTile.reset();
        f.hasGeometry = false;
        std::string message;
        f.baker->setCompletionCallback([&message](bool, const std::string& text, const std::string&) { message = text; });
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Failed);
        CHECK(message == "Nothing in the world can be walked on, so there is no navmesh to save");
        CHECK((snapshotOf(f.outputDir) == files));
    }

    TEST_CASE("VK-1969: a world bake gets no drop links of the navmesh before it")
    {
        BakeFixture f;
        f.provider.navmeshExists = true;
        navigation::NavmeshOffMeshConnection drop;
        drop.start = glm::vec3(40.0f, 3.0f, 10.0f);
        f.manager.setGeneratedLinks({drop});
        REQUIRE(f.manager.bakeSingleTile(0, 0));
        CHECK(f.provider.builtLinks == 0);
        REQUIRE(f.manager.bakeSingleTile(1, 0));
        CHECK(f.provider.builtLinks == 1);

        f.allSectors = {{0, 0}}; // tile (1, 0) is one of its four
        REQUIRE(f.start());
        REQUIRE(f.runToCompletion());
        CHECK(f.provider.bakedTiles.size() == 6);
        CHECK(f.provider.builtLinks == 1);
        navigation::NavmeshTileCache cache(f.outputDir.string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.tileCoords.size() == 4);
        CHECK(index.generatedLinks.empty());
    }

    TEST_CASE("VK-1979: a world bake names the tiles that changed after they were baked")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}};
        REQUIRE(f.start());
        REQUIRE(f.pumpUntilTileWritten()); // sector (0, 0) is baked, or its last tiles are on their way
        while (f.manager.getPendingWorldBakeCount() > 0)
            f.manager.pollTileBakeCompletions();

        f.manager.markAreaDirty({10.0f, 0.0f, 10.0f}, {11.0f, 1.0f, 11.0f}); // tile (0, 0)
        f.manager.markAreaDirty({80.0f, 0.0f, 10.0f}, {81.0f, 1.0f, 11.0f}); // tile (2, 0): not baked yet
        f.manager.markTileDirty(1, 1);                                      // a brush

        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
        const auto changed = f.manager.endWorldBake();
        CHECK(changed.size() == 2);
        CHECK(changed.contains({0, 0}));
        CHECK(changed.contains({1, 1}));
        CHECK_FALSE(f.manager.isWorldBakeRunning());
    }

    TEST_CASE("start fails without sectors and while already running")
    {
        BakeFixture f;

        CHECK_FALSE(f.start());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Failed);

        f.allSectors = {{0, 0}};
        f.loadsComplete = false; // keep it running
        REQUIRE(f.start());
        CHECK_FALSE(f.start());
        f.baker->cancel();
    }

    TEST_CASE("a bake waits for a sector as long as others still get ready")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
        f.loadsComplete = false;
        REQUIRE(f.start());
        for (const auto& coord : f.allSectors)
        {
            f.time += std::chrono::seconds(25);
            f.pump(200);
            REQUIRE(f.baker->isRunning());
            f.loadingSectors.erase(coord);
            f.loadedSectors.insert(coord);
            f.pump(1);
        }
        f.loadsComplete = true;
        REQUIRE(f.runToCompletion());
        CHECK(f.baker->getProgress().state == events::navmesh::WorldNavmeshBakeState::Complete);
        CHECK(f.provider.bakedTiles.size() == 16);
    }

    TEST_CASE("a bake starts at once on a sector that is loaded")
    {
        BakeFixture f;
        f.allSectors = {{0, 0}};
        f.loadedSectors.insert({0, 0});

        REQUIRE(f.start());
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

        REQUIRE(f.start());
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

    TEST_CASE("VK-1949: a sector the user edited during the bake stays loaded, however the bake ends")
    {
        WorldBakeServiceFixture f("VertexForge_VK1949_Bake");
        using State = WorldBakeServiceFixture::State;

        State expected = State::Complete;
        SUBCASE("it is complete") { expected = State::Complete; }
        SUBCASE("the user cancels it") { expected = State::Cancelled; }
        SUBCASE("it fails") { expected = State::Failed; }
        f.provider.allTilesThrow = expected == State::Failed;

        REQUIRE(f.startBake());
        REQUIRE(f.runUntilLampIsLoaded());
        REQUIRE(f.bakeState() == State::Baking);
        f.setIntensity(f.lamp(), 5.0f);
        if (expected == State::Cancelled)
            f.dispatcher().execute(events::navmesh::CancelWorldNavmeshBakeCommand{});
        REQUIRE(f.runUntilBakeEnds());
        CHECK(f.bakeState() == expected);

        f.runFrames(3);
        CHECK(f.stateOf(world_test::origin) == ::world::SectorState::Loaded);
        REQUIRE(f.alive(f.lampUuid));
        CHECK(f.intensityOf(f.lampUuid) == 5.0f);
        CHECK(f.stateOf(f.farSector) == ::world::SectorState::Unloaded);
        CHECK_FALSE(f.alive(f.rockUuid));
    }

    TEST_CASE("VK-1949: an entity that crosses a sector border during the bake stays")
    {
        WorldBakeServiceFixture f("VertexForge_VK1949_Border");
        REQUIRE(f.startBake());
        REQUIRE(f.runUntilLampIsLoaded());

        float x = 0.0f;
        SUBCASE("into a sector that has no file yet") { x = 250.0f; }
        SUBCASE("into a sector that the bake loads later") { x = 840.0f; }
        f.moveTo(f.lamp(), glm::vec3(x, 0.0f, 50.0f));

        REQUIRE(f.runUntilBakeEnds());
        CHECK(f.bakeState() == WorldBakeServiceFixture::State::Complete);
        f.runFrames(3);
        REQUIRE(f.alive(f.lampUuid));
        CHECK(f.positionX(f.lampUuid) == x);
        CHECK(f.listings(f.lampUuid).size() == 1);
    }

    TEST_CASE("VK-1949: Play during a world bake unloads nothing")
    {
        WorldBakeServiceFixture f("VertexForge_VK1949_Play");
        REQUIRE(f.startBake());
        REQUIRE(f.runUntilLampIsLoaded());
        REQUIRE(f.bakeState() == WorldBakeServiceFixture::State::Baking);

        f.navmesh.update(true, 0.0f); // Play is paused: no game time
        CHECK(f.bakeState() == WorldBakeServiceFixture::State::Cancelled);
        f.navmesh.update(true, 0.0f);
        CHECK(f.stateOf(world_test::origin) == ::world::SectorState::Loaded);
        CHECK(f.alive(f.lampUuid));
    }

    TEST_CASE("VK-1979: the old navmesh stays in use until the world bake is complete")
    {
        WorldBakeServiceFixture f("VertexForge_VK1979_Swap");
        using State = WorldBakeServiceFixture::State;

        REQUIRE(f.startBake());
        CHECK_FALSE(f.navmesh.hasNavmesh());
        CHECK_FALSE(f.sceneNamesNavmesh());
        REQUIRE(f.runUntilBakeEnds());
        REQUIRE(f.bakeState() == State::Complete);
        REQUIRE(f.results.size() == 1);
        CHECK(f.results[0].success);
        CHECK(f.navmesh.hasNavmesh());
        CHECK(f.sceneNamesNavmesh());
        CHECK(f.tileStatus().size() == WorldBakeServiceFixture::tileCount);
        CHECK(f.dirtyTiles() == 0);
        CHECK(f.dispatcher().query(events::navmesh::IsNavmeshStreamingEnabledQuery{}));

        // The second one has other settings.
        const int clears = f.provider.clears;
        const auto files = snapshotOf(f.navmeshDir());
        REQUIRE(f.startBake(0.5f));
        const auto isOldOne = [&f]
        {
            return f.navmesh.hasNavmesh() && f.bakedAgentRadius() == 0.25f && f.sceneNamesNavmesh() &&
                   f.tileStatus().size() == WorldBakeServiceFixture::tileCount;
        };
        REQUIRE(f.runUntil([&] { return !isOldOne() || fs::exists(f.navmeshDir() / "tiles_2"); }));
        CHECK(isOldOne());
        REQUIRE(f.bakeState() == State::Baking);

        SUBCASE("the user cancels it")
        {
            f.dispatcher().execute(events::navmesh::CancelWorldNavmeshBakeCommand{});
            f.runFrames(3);
            CHECK(isOldOne());
            CHECK((snapshotOf(f.navmeshDir()) == files));
            REQUIRE(f.results.size() == 2);
            CHECK_FALSE(f.results[1].success);
        }
        SUBCASE("it is complete")
        {
            // The user sculpts the terrain where the bake is done: that changes the tile and the four around it.
            REQUIRE(f.runUntil([&f]
            {
                return f.dispatcher().query(events::navmesh::GetWorldNavmeshBakeProgressQuery{}).sectorsDone > 0;
            }));
            events::brush::BrushAppliedNotification brush;
            brush.position = world_test::originPosition; // on tile (1, 1)
            f.dispatcher().publish(brush);

            REQUIRE(f.runUntilBakeEnds());
            CHECK(f.bakeState() == State::Complete);
            CHECK(f.bakedAgentRadius() == 0.5f);
            CHECK(f.tileStatus().size() == WorldBakeServiceFixture::tileCount);
            CHECK(fs::exists(f.navmeshDir() / "tiles_2"));
            CHECK_FALSE(fs::exists(f.navmeshDir() / "tiles_1"));

            // Those tiles are baked again when their sector is there.
            f.runFrames(5);
            CHECK(f.stateOf(world_test::origin) == ::world::SectorState::Unloaded);
            CHECK(f.dirtyTiles() == 5);
            const size_t bakedBefore = f.provider.bakedTiles.size();
            REQUIRE(f.loadAndWait(world_test::origin));
            for (int i = 0; i < 500 && f.dirtyTiles() > 0; ++i)
            {
                f.runFrames(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(f.dirtyTiles() == 0);
            CHECK(f.provider.bakedTiles.size() == bakedBefore + 5);
        }
        CHECK(f.provider.clears == clears);
    }

    TEST_CASE("VK-1969: an obstacle that is added or deleted counts, a sector that streams in or out does not")
    {
        WorldBakeServiceFixture f("VertexForge_VK1969_World");
        const auto addObstacle = [&f]
        {
            f.registry().emplace<components::NavmeshObstacleComponent>(f.raw(f.lamp())); // on tile (1, 1)
        };
        const auto announceIt = [&f]
        {
            events::navmesh::NavmeshSourceAddedNotification added;
            added.entity = f.lamp();
            f.dispatcher().publish(added);
        };

        SUBCASE("added while a world bake runs, after its tile was baked")
        {
            REQUIRE(f.startBake());
            const auto timesBaked = [&f]
            {
                return std::ranges::count(f.provider.bakedTiles, navigation::NavmeshTileCoord{1, 1});
            };
            REQUIRE(f.runUntil([&] { return timesBaked() > 0; }));
            REQUIRE(f.alive(f.lampUuid));
            addObstacle();
            announceIt();
            REQUIRE(f.runUntilBakeEnds());
            CHECK(f.bakeState() == WorldBakeServiceFixture::State::Complete);
            f.runFrames(5);
            CHECK(f.stateOf(world_test::origin) == ::world::SectorState::Loaded); // because of the edit
            CHECK(timesBaked() == 2);
            CHECK(f.dirtyTiles() == 0);
        }
        SUBCASE("with a sector")
        {
            REQUIRE(f.startBake());
            REQUIRE(f.runUntilBakeEnds());
            f.runFrames(5);
            REQUIRE(f.stateOf(world_test::origin) == ::world::SectorState::Unloaded);

            REQUIRE(f.loadAndWait(world_test::origin));
            REQUIRE(f.alive(f.lampUuid));
            addObstacle(); // as if its file had it
            const size_t bakedBefore = f.provider.bakedTiles.size();
            f.runFrames(5);
            CHECK(f.dirtyTiles() == 0);

            SUBCASE("that streams out")
            {
                REQUIRE(f.worldService.unloadSector(0, world_test::origin));
                REQUIRE(f.runUntil([&f] { return !f.alive(f.lampUuid); }));
                f.runFrames(5);
                CHECK(f.dirtyTiles() == 0);
                CHECK(f.provider.bakedTiles.size() == bakedBefore);
            }
            SUBCASE("where the user deletes it")
            {
                REQUIRE(f.deleteEntity(f.lamp()));
                f.runFrames(1);
                CHECK(f.dirtyTiles() == 1);
            }
        }
    }

    TEST_CASE("VK-1979: a world bake stops when its world or the navmesh goes away")
    {
        WorldBakeServiceFixture f("VertexForge_VK1979_Stop");
        REQUIRE(f.startBake());
        REQUIRE(f.runUntil([&f] { return fs::exists(f.navmeshDir() / "tiles_1"); }));
        REQUIRE(f.bakeState() == WorldBakeServiceFixture::State::Baking);

        SUBCASE("the navmesh is cleared, as for another scene") { f.navmesh.clearNavmesh(); }
        SUBCASE("the world is closed") { f.worldService.clearWorld(); }
        SUBCASE("another world is opened") { REQUIRE(f.worldService.loadWorld(f.writeOtherWorld())); }
        SUBCASE("another navmesh is loaded")
        {
            const std::string other = (f.project / "other").string();
            REQUIRE(navigation::NavmeshTileCache(other).saveIndex({}));
            REQUIRE(f.navmesh.loadNavmeshTiled(other));
        }
        CHECK(f.bakeState() == WorldBakeServiceFixture::State::Cancelled);
        f.runFrames(20);
        CHECK(f.bakeState() == WorldBakeServiceFixture::State::Cancelled);
        CHECK(f.results.size() == 1);
        CHECK_FALSE(fs::exists(f.navmeshDir() / "tiles_1"));
        CHECK_FALSE(fs::exists(f.navmeshDir() / "index.vfNavIndex"));
    }

    TEST_CASE("VK-1979: a new navmesh that cannot be loaded leaves none in use")
    {
        WorldBakeServiceFixture f("VertexForge_VK1979_LoadFails");
        REQUIRE(f.startBake());
        REQUIRE(f.runUntilBakeEnds());
        REQUIRE(f.navmesh.hasNavmesh());

        f.provider.initSucceeds = false;
        REQUIRE(f.startBake(0.5f));
        REQUIRE(f.runUntilBakeEnds());
        REQUIRE(f.results.size() == 2);
        CHECK_FALSE(f.results[1].success);
        CHECK(f.results[1].message.starts_with("The new navmesh is saved, but"));
        CHECK_FALSE(f.navmesh.hasNavmesh());
        CHECK(f.tileStatus().empty()); // no cache that could write the old index over the new one

        navigation::NavmeshTileCache cache(f.navmeshDir().string());
        navigation::NavmeshTileIndex index;
        REQUIRE(cache.loadIndex(index));
        CHECK(index.settings.agentRadius == 0.5f);
        CHECK(index.tileCoords.size() == WorldBakeServiceFixture::tileCount);
    }

    TEST_CASE("VK-1979: a navmesh opened by hand that cannot be used does not mix with the one before it")
    {
        WorldBakeServiceFixture f("VertexForge_VK1979_OpenFails");
        REQUIRE(f.startBake());
        REQUIRE(f.runUntilBakeEnds());
        const std::string other = (f.project / "other").string();

        // There is no index, so the old navmesh is not touched.
        CHECK_FALSE(f.navmesh.loadNavmeshTiled(other));
        CHECK(f.navmesh.hasNavmesh());
        CHECK(f.tileStatus().size() == WorldBakeServiceFixture::tileCount);

        navigation::NavmeshTileIndex index;
        index.settings.agentRadius = 0.7f;
        REQUIRE(navigation::NavmeshTileCache(other).saveIndex(index));
        f.provider.initSucceeds = false;
        CHECK_FALSE(f.navmesh.loadNavmeshTiled(other));
        CHECK_FALSE(f.navmesh.hasNavmesh());
        CHECK(f.tileStatus().empty());
        CHECK(f.bakedAgentRadius() == 0.25f);

        f.provider.initSucceeds = true;
        REQUIRE(f.navmesh.loadNavmeshTiled(f.navmeshDir().string()));
        CHECK(f.tileStatus().size() == WorldBakeServiceFixture::tileCount);
    }

    TEST_CASE("VK-1931: paused Play is Play: it stops a world bake and refuses a new one")
    {
        WorldBakeServiceFixture f("VertexForge_VK1931_Bake");
        using State = WorldBakeServiceFixture::State;

        const auto sceneRoot = f.registry().create();
        f.registry().emplace<components::NavmeshComponent>(sceneRoot);
        const auto namesOldNavmesh = [&] { return f.registry().all_of<components::NavmeshComponent>(sceneRoot); };

        f.navmesh.update(false, 0.0f);
        REQUIRE(f.startBake());
        REQUIRE(f.bakeState() == State::Baking);
        CHECK(namesOldNavmesh()); // Play takes its copy of the scene now

        f.navmesh.update(true, 0.0f); // Play is paused: no game time
        CHECK(f.bakeState() == State::Cancelled);
        CHECK(namesOldNavmesh());
        CHECK_FALSE(f.startBake());

        f.navmesh.update(false, 0.0f); // back in Edit mode
        CHECK(f.startBake());
        f.dispatcher().execute(events::navmesh::CancelWorldNavmeshBakeCommand{});
        CHECK(namesOldNavmesh());
        f.navmesh.clearNavmesh();
        CHECK_FALSE(namesOldNavmesh());
        f.registry().destroy(sceneRoot);
    }
}
