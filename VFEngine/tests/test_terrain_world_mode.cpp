// VK-1845 — terrain and World mode, through the REAL TerrainService handlers: what a closing sector may unload,
// what a closed world gives back, and the streaming settings a save keeps. CPU-only, like
// test_terrain_authoring_queries.cpp, whose fixture order this follows: a terrain is deleted before the service that
// owns its grid.

#include <doctest.h>

#include "events/EventDispatcher.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "impl/scene/TerrainService.hpp"
#include <asset/AssetDatabase.hpp>
#include <math/Frustum.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <terrain/TerrainTile.hpp>
#include <world/WorldTypes.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace
{
    constexpr float kTileSize = 32.0f;

    // One tile per sector, so a sector and its tile have the same coordinates.
    world::SectorConfig oneTileSectors()
    {
        return world::alignSectorConfigToTerrain(kTileSize, 1);
    }

    struct TerrainWorldFixture
    {
        TerrainWorldFixture()
        {
            asset::AssetDatabase::instance().clear();

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            service.registerEventHandlers();
            dispatcher.registerQueryHandler<events::world::IsWorldModeQuery>(
                [this](const events::world::IsWorldModeQuery&) { return worldMode; });
            dispatcher.registerQueryHandler<events::world::GetSectorConfigQuery>(
                [](const events::world::GetSectorConfigQuery&) { return oneTileSectors(); });
            dispatcher.registerQueryHandler<events::world::GetWorldStreamingStatsQuery>(
                [](const events::world::GetWorldStreamingStatsQuery&) { return world::SectorStreamingConfig{}; });
            dispatcher.registerQueryHandler<events::world::GetLoadedSectorCoordsQuery>(
                [](const events::world::GetLoadedSectorCoordsQuery&) { return std::vector<world::SectorCoord>{}; });

            static std::atomic<uint32_t> sequence{0};
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            folder = std::filesystem::temp_directory_path() /
                     ("vertexforge-vk1845-terrain-" + std::to_string(stamp) + "-" +
                      std::to_string(sequence.fetch_add(1)));
            std::filesystem::create_directories(folder);
        }

        ~TerrainWorldFixture()
        {
            for (const services::EntityHandle terrain : terrains)
                service.deleteTerrain(terrain); // refuses one that is already gone
            events::EventDispatcher::instance().clear(); // the service leaves its subscriptions behind
            std::error_code ec;
            std::filesystem::remove_all(folder, ec);
        }

        TerrainWorldFixture(const TerrainWorldFixture&) = delete;
        TerrainWorldFixture& operator=(const TerrainWorldFixture&) = delete;

        // Tiles (-1, -1) (0, -1) (-1, 0) (0, 0).
        services::EntityHandle createTerrain()
        {
            services::TerrainCreationData creation;
            creation.tilesX = 2;
            creation.tilesZ = 2;
            creation.resolution = 0;
            creation.worldTileSize = kTileSize;
            creation.maxHeight = 100.0f;
            creation.minHeight = -10.0f;
            return keep(service.createTerrain(creation));
        }

        services::EntityHandle loadTerrain()
        {
            events::terrain::LoadTerrainCommand cmd;
            cmd.path = terrainPath();
            return keep(events::EventDispatcher::instance().execute(cmd));
        }

        void saveTerrain(services::EntityHandle terrain)
        {
            events::terrainAuthoring::SaveTerrainsCommand cmd;
            cmd.requests = {{terrain, terrainPath()}};
            const auto outcomes = events::EventDispatcher::instance().execute(cmd);
            REQUIRE(outcomes.size() == 1);
            REQUIRE(outcomes[0].success);
        }

        void openWorld()
        {
            worldMode = true;
            events::EventDispatcher::instance().publish(events::world::WorldLoadedNotification{});
        }

        void closeWorld()
        {
            worldMode = false;
            events::EventDispatcher::instance().publish(events::world::WorldClosedNotification{});
        }

        void activateSector(const world::SectorCoord& coord)
        {
            events::world::SectorActivatedNotification notification;
            notification.coord = coord;
            notification.sectorConfig = oneTileSectors();
            events::EventDispatcher::instance().publish(notification);
        }

        void deactivateSector(const world::SectorCoord& coord)
        {
            events::world::SectorDeactivatedNotification notification;
            notification.coord = coord;
            notification.sectorConfig = oneTileSectors();
            events::EventDispatcher::instance().publish(notification);
        }

        // The once-per-frame terrain tick, with the camera at the origin.
        void tick() { service.getRawVisibleTiles(math::Frustum{}, glm::vec3{0.0f}); }

        [[nodiscard]] bool hasTile(int32_t x, int32_t z)
        {
            const auto tiles = service.getAllLoadedTiles();
            return std::ranges::any_of(tiles, [&](const terrain::TerrainTile* tile)
            {
                return tile->coord.x == x && tile->coord.z == z;
            });
        }

        [[nodiscard]] std::size_t tileCount() { return service.getAllLoadedTiles().size(); }

        [[nodiscard]] static uint32_t pendingActions()
        {
            return events::EventDispatcher::instance().query(
                events::terrain::GetPendingSectorTileActionCountQuery{});
        }

        [[nodiscard]] static bool isStreaming(services::EntityHandle terrain)
        {
            events::terrain::IsTerrainStreamingEnabledQuery query;
            query.terrainEntity = terrain;
            return events::EventDispatcher::instance().query(query);
        }

        static void setStreaming(services::EntityHandle terrain)
        {
            events::terrain::SetTerrainStreamingConfigCommand config;
            config.terrainEntity = terrain;
            config.loadRadius = 300.0f;
            config.unloadRadius = 400.0f;
            config.maxLoadsPerFrame = 2;
            config.maxUnloadsPerFrame = 3;
            events::EventDispatcher::instance().execute(config);

            events::terrain::SetTerrainStreamingEnabledCommand enable;
            enable.terrainEntity = terrain;
            enable.enabled = true;
            events::EventDispatcher::instance().execute(enable);
        }

        static void checkStreamingSettings(services::EntityHandle terrain)
        {
            CHECK(isStreaming(terrain));
            events::terrain::GetTerrainStreamingConfigQuery query;
            query.terrainEntity = terrain;
            const auto config = events::EventDispatcher::instance().query(query);
            CHECK(config.loadRadius == 300.0f);
            CHECK(config.unloadRadius == 400.0f);
            CHECK(config.maxLoadsPerFrame == 2);
            CHECK(config.maxUnloadsPerFrame == 3);
        }

        std::shared_ptr<scene::SceneGraphSystem> sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::TerrainService service{sceneGraph};
        bool worldMode = false;

    private:
        [[nodiscard]] std::string terrainPath() const { return (folder / "hills.vfTerrain").generic_string(); }

        services::EntityHandle keep(services::EntityHandle terrain)
        {
            REQUIRE(terrain.isValid());
            terrains.push_back(terrain);
            return terrain;
        }

        std::filesystem::path folder;
        std::vector<services::EntityHandle> terrains;
    };
}

TEST_SUITE("TerrainWorldMode")
{
    TEST_CASE("terrain_world_mode: a terrain that was never saved keeps its tiles when their sector unloads")
    {
        TerrainWorldFixture fixture;
        fixture.createTerrain();
        fixture.openWorld();

        fixture.deactivateSector({0, 0});
        fixture.tick();

        CHECK(fixture.tileCount() == 4); // no file could give the tile back
    }

    TEST_CASE("terrain_world_mode: a sector unloads and reloads the tile the file holds, never an unsaved one")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        REQUIRE(fixture.service.addTile(terrain, 1, 0)); // after the save

        fixture.deactivateSector({0, 0});
        fixture.deactivateSector({1, 0});
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0));
        CHECK(fixture.hasTile(1, 0));
        CHECK_FALSE(fixture.service.streamOutTile(terrain, 1, 0));
        CHECK(fixture.tileCount() == 4);

        fixture.activateSector({0, 0});
        fixture.tick();
        CHECK(fixture.hasTile(0, 0));
        CHECK(fixture.tileCount() == 5);
    }

    TEST_CASE("terrain_world_mode: the last event of a sector decides what happens to its tiles")
    {
        TerrainWorldFixture fixture;
        fixture.saveTerrain(fixture.createTerrain());
        fixture.openWorld();

        SUBCASE("unloaded and loaded again before the tick")
        {
            fixture.deactivateSector({0, 0});
            fixture.deactivateSector({-1, 0});
            REQUIRE(TerrainWorldFixture::pendingActions() == 2);
            fixture.activateSector({0, 0});
            CHECK(TerrainWorldFixture::pendingActions() == 1); // the other sector's
            fixture.tick();
            CHECK(fixture.hasTile(0, 0)); // was a hole in the ground of a loaded sector
            CHECK_FALSE(fixture.hasTile(-1, 0));
        }
        SUBCASE("loaded and unloaded again before the tick")
        {
            fixture.deactivateSector({0, 0});
            fixture.tick();
            REQUIRE_FALSE(fixture.hasTile(0, 0));
            fixture.activateSector({0, 0});
            REQUIRE(TerrainWorldFixture::pendingActions() == 1);
            fixture.deactivateSector({0, 0});
            CHECK(TerrainWorldFixture::pendingActions() == 0);
            fixture.tick();
            CHECK_FALSE(fixture.hasTile(0, 0));
        }
        SUBCASE("announced twice")
        {
            fixture.deactivateSector({0, 0});
            fixture.tick();
            fixture.activateSector({0, 0});
            fixture.activateSector({0, 0});
            CHECK(TerrainWorldFixture::pendingActions() == 1);
            fixture.tick();
            CHECK(fixture.hasTile(0, 0));
        }
        CHECK(TerrainWorldFixture::pendingActions() == 0);
    }

    TEST_CASE("terrain_world_mode: a tile action that cannot succeed leaves the queue")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.deactivateSector({0, 0});

        SUBCASE("the tile is gone already")
        {
            REQUIRE(fixture.service.streamOutTile(terrain, 0, 0));
        }
        SUBCASE("the tile is there already")
        {
            fixture.tick();
            fixture.activateSector({0, 0});
            REQUIRE(fixture.service.streamInTile(terrain, 0, 0));
        }
        SUBCASE("the terrain is gone")
        {
            REQUIRE(fixture.service.deleteTerrain(terrain));
        }
        REQUIRE(TerrainWorldFixture::pendingActions() == 1);
        fixture.tick(); // the loading screen waits for this count
        CHECK(TerrainWorldFixture::pendingActions() == 0);
    }

    TEST_CASE("terrain_world_mode: closing the world brings back the tiles its sectors unloaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle written = fixture.createTerrain();
        bool streams = false;
        SUBCASE("a terrain without streaming") {}
        SUBCASE("a terrain with streaming")
        {
            streams = true;
            TerrainWorldFixture::setStreaming(written);
        }
        fixture.saveTerrain(written);
        REQUIRE(fixture.service.deleteTerrain(written));

        fixture.openWorld();
        const services::EntityHandle terrain = fixture.loadTerrain();
        REQUIRE(fixture.tileCount() == 4);
        fixture.deactivateSector({0, 0});
        fixture.tick();
        REQUIRE_FALSE(fixture.hasTile(0, 0));

        fixture.closeWorld();
        fixture.tick();
        CHECK(fixture.hasTile(0, 0));
        CHECK(fixture.tileCount() == 4);
        if (streams)
            TerrainWorldFixture::checkStreamingSettings(terrain); // it has its own streamer again
        else
            CHECK_FALSE(TerrainWorldFixture::isStreaming(terrain));
    }

    TEST_CASE("terrain_world_mode: a save in World mode keeps the terrain's own streaming settings")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle written = fixture.createTerrain();
        TerrainWorldFixture::setStreaming(written);
        fixture.saveTerrain(written);
        REQUIRE(fixture.service.deleteTerrain(written));

        fixture.openWorld();
        const services::EntityHandle inWorld = fixture.loadTerrain();
        fixture.saveTerrain(inWorld); // wrote "streaming off" and the default radii
        REQUIRE(fixture.service.deleteTerrain(inWorld));
        fixture.closeWorld();

        TerrainWorldFixture::checkStreamingSettings(fixture.loadTerrain());
    }

    TEST_CASE("terrain_world_mode: a scene without terrain also leaves World mode when it is cleared")
    {
        TerrainWorldFixture fixture;
        fixture.openWorld();
        fixture.worldMode = false;
        events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});

        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::setStreaming(terrain); // refused while the service believes a world is open
        TerrainWorldFixture::checkStreamingSettings(terrain);
    }
}
