// VK-1845 — terrain and World mode, through the REAL TerrainService handlers: what a closing sector may unload,
// what a closed world gives back, and the streaming settings, vegetation and foliage that a save keeps. The files of
// plants that are not in memory are the work of TerrainPlantFiles. CPU-only, like test_terrain_authoring_queries.cpp,
// whose fixture order this follows: a terrain is deleted before the service that owns its grid.

#include <doctest.h>

#include "events/EventDispatcher.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/foliage/FoliageEvents.hpp"
#include "data/TerrainSaveJob.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/terrain/CaveBrushEvents.hpp"
#include "events/terrain/HeightLayerUndoEvents.hpp"
#include "events/terrain/SplineTerrainEvents.hpp"
#include "events/terrain/SplineTerrainUndoEvents.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/terrain/TerrainStrokeEvents.hpp"
#include "events/vegetation/GrassEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "impl/navigation/SceneGeometryCollector.hpp"
#include "impl/scene/TerrainService.hpp"
#include <asset/AssetDatabase.hpp>
#include <math/Frustum.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <terrain/TerrainFileAccess.hpp>
#include <terrain/TerrainFileCache.hpp>
#include <terrain/TerrainSerializer.hpp>
#include <terrain/TerrainTile.hpp>
#include <world/WorldTypes.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "test_terrain_fixture.hpp"

using namespace terrain_test;

TEST_SUITE("TerrainWorldMode")
{
    TEST_CASE("terrain_world_mode: a terrain that was never saved keeps its tiles when their sector unloads")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.openWorld();

        fixture.deactivateSector({0, 0});
        fixture.tick();

        CHECK(fixture.tileCount() == 4); // no file could give the tile back

        fixture.saveTerrain(terrain);
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0)); // now one can
        CHECK(fixture.tileCount() == 3);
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

    TEST_CASE("terrain_world_mode: a sector that does not fit the tiles streams the ones that begin in it (VK-1946)")
    {
        TerrainWorldFixture fixture;
        fixture.saveTerrain(fixture.createTerrain());
        fixture.openWorld();

        // Half a tile wide: tile (-1, 0) begins at x = -32, in sector -2. By index it would be a tile of sector -1.
        world::SectorConfig config;
        config.sectorWorldSize = kTileSize / 2.0f;
        config.tilesPerSector = 1;
        const auto announce = [&config](auto notification, const world::SectorCoord& coord)
        {
            notification.coord = coord;
            notification.sectorConfig = config;
            events::EventDispatcher::instance().publish(notification);
        };

        announce(events::world::SectorDeactivatedNotification{}, {-1, 0});
        CHECK(TerrainWorldFixture::pendingActions() == 0);
        announce(events::world::SectorDeactivatedNotification{}, {-2, 0});
        CHECK(TerrainWorldFixture::pendingActions() == 1);
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(-1, 0));
        CHECK(fixture.hasTile(0, 0));

        announce(events::world::SectorActivatedNotification{}, {-2, 0});
        CHECK(TerrainWorldFixture::pendingActions() == 1);
        announce(events::world::SectorDeactivatedNotification{}, {-1, 0}); // takes nothing back that is not its own
        CHECK(TerrainWorldFixture::pendingActions() == 1);
        fixture.tick();
        CHECK(fixture.hasTile(-1, 0));
    }

    TEST_CASE("terrain_world_mode: a tile action that cannot succeed leaves the queue")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.deactivateSector({0, 0});
        uint32_t queued = 1;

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
            queued = 0; // it took its actions with it
        }
        REQUIRE(TerrainWorldFixture::pendingActions() == queued);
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

    TEST_CASE("terrain_world_mode: a save keeps the vegetation and foliage of the tiles a sector unloaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::plant(-1, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.deactivateSector({0, 0});
        fixture.tick();
        REQUIRE_FALSE(fixture.hasTile(0, 0));

        REQUIRE(fixture.trySaveWhole(terrain)); // brings the tile back
        REQUIRE(fixture.hasTile(0, 0));
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0)); // only for the save

        REQUIRE(fixture.service.deleteTerrain(terrain));
        fixture.closeWorld();
        fixture.loadTerrain();
        TerrainWorldFixture::checkPlants(0, 0, 1);
        TerrainWorldFixture::checkPlants(-1, 0, 1);
        TerrainWorldFixture::checkPlants(-1, -1, 0);
    }

    TEST_CASE("terrain_world_mode: erased vegetation and foliage do not come back")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        TerrainWorldFixture::eraseAllPlants();
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.deleteTerrain(terrain));

        fixture.loadTerrain();
        TerrainWorldFixture::checkPlants(0, 0, 0);
    }

    TEST_CASE("terrain_world_mode: a save leaves a vegetation or foliage file that could not be read")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle written = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(written);
        REQUIRE(fixture.service.deleteTerrain(written));

        const PlantPaths files = fixture.plantFiles();
        const PlantPaths copies = fixture.plantFiles("copy");
        std::array<std::string, 2> whole;
        for (std::size_t i = 0; i < files.size(); ++i)
        {
            whole[i] = bytesOf(files[i]);
            REQUIRE(whole[i].size() > 4);
            std::filesystem::resize_file(files[i], whole[i].size() - 4);
        }
        const std::array<std::string, 2> damaged = {bytesOf(files[0]), bytesOf(files[1])};

        const services::EntityHandle terrain = fixture.loadTerrain();
        TerrainWorldFixture::checkPlants(0, 0, 0);
        fixture.saveTerrain(terrain);
        for (std::size_t i = 0; i < files.size(); ++i)
            CHECK(bytesOf(files[i]) == damaged[i]);

        // An edit would put a few plants in the place of all that the files may still hold.
        TerrainWorldFixture::checkCanEditPlants(0, 0, false);
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::eraseAllPlants();
        TerrainWorldFixture::checkPlants(0, 0, 0);
        CHECK_FALSE(fixture.isSaveDirty(terrain));

        REQUIRE(fixture.trySaveTerrain(terrain, "copy"));
        for (std::size_t i = 0; i < files.size(); ++i)
            CHECK(bytesOf(copies[i]) == damaged[i]);

        for (std::size_t i = 0; i < copies.size(); ++i) // the user repairs them
        {
            std::ofstream(copies[i], std::ios::binary) << whole[i];
            std::filesystem::last_write_time(copies[i], std::filesystem::last_write_time(files[i]) + std::chrono::hours(1));
        }
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::checkPlants(0, 0, 2);
    }

    TEST_CASE("terrain_world_mode: a vegetation or foliage file that cannot be written fails the save")
    {
        TerrainWorldFixture fixture;
        events::EventDispatcher::instance().registerQueryHandler<events::vegetation::GetBillboardPaletteQuery>(
            [](const events::vegetation::GetBillboardPaletteQuery&)
            {
                return std::vector<vegetation::BillboardPaletteEntry>(1);
            });
        events::foliage::SetFoliagePaletteCommand palette;
        palette.palette.resize(1);
        events::EventDispatcher::instance().execute(palette);
        events::foliage::SetFoliageScatterProfileCommand profile;
        profile.profile.rules.resize(1);
        events::EventDispatcher::instance().execute(profile);

        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        CHECK_FALSE(fixture.service.getTerrainData(terrain)->saveDirty);

        for (const char* name : {"hills_vegetation/tile_0_0.vfVegInstances", "hills_vegetation/billboard_palette.vfBillboard",
                                 "hills_foliage/tile_0_0.vfFoliage", "hills_foliage/foliage_palette.json",
                                 "hills_foliage/foliage_scatter.json"})
        {
            CAPTURE(std::string(name));
            const std::filesystem::path path = fixture.fileBesideTerrain(name);
            REQUIRE(std::filesystem::exists(path));
            std::filesystem::permissions(path, std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                                                   std::filesystem::perms::others_write,
                                         std::filesystem::perm_options::remove);
            CHECK_FALSE(fixture.trySaveTerrain(terrain));
            CHECK(fixture.service.getTerrainData(terrain)->saveDirty); // so the next save tries again

            std::filesystem::permissions(path, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
            CHECK(fixture.trySaveTerrain(terrain));
            CHECK_FALSE(fixture.service.getTerrainData(terrain)->saveDirty);
        }
    }

    // VK-1962: the terrain's billboard palette keeps its textures loaded, and gives them back.
    TEST_CASE("terrain_world_mode: a loaded terrain counts the textures of its palette once")
    {
        TerrainWorldFixture fixture;
        const asset::AssetGUID guid = asset::AssetGUID::generate();
        vegetation::BillboardPaletteEntry entry;
        entry.texturePath = "C:/vf-terrain-palette-test/grass.vfImage";
        asset::AssetDatabase::instance().registerAssetWithGUID(guid, entry.texturePath, resource::AssetType::Texture);
        events::EventDispatcher::instance().registerQueryHandler<events::vegetation::GetBillboardPaletteQuery>(
            [entry](const events::vegetation::GetBillboardPaletteQuery&) { return std::vector{entry}; });
        const services::EntityHandle written = fixture.createTerrain();
        fixture.saveTerrain(written);
        REQUIRE(fixture.service.deleteTerrain(written));

        auto& lifecycle = resource::AssetLifecycleManager::instance();
        const auto count = [&] { return lifecycle.getAssetEntry(guid).refCount; };
        REQUIRE(count() == 0);

        // From the editor.
        const services::EntityHandle opened = fixture.loadTerrain();
        CHECK(count() == 1);
        REQUIRE(fixture.service.deleteTerrain(opened));
        CHECK(count() == 0);

        // With a scene: SceneLoadedNotification counts every entity afterwards.
        lifecycle.acquire(guid, resource::AssetType::Texture); // the resource cache's own reference
        scene::EntityRegistry::setSceneTransitioning(true);
        const services::EntityHandle inScene = fixture.loadTerrain();
        const uint32_t whileLoading = count();
        REQUIRE(fixture.service.deleteTerrain(inScene));
        const uint32_t afterClear = count();
        scene::EntityRegistry::setSceneTransitioning(false);
        CHECK(whileLoading == 1);
        CHECK(afterClear == 1);
        lifecycle.release(guid);
    }

    TEST_CASE("terrain_world_mode: a terrain counts its material once, whatever way it got it")
    {
        TerrainWorldFixture fixture;
        auto& dispatcher = events::EventDispatcher::instance();
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        const std::string rock = fixture.fileBesideTerrain("rock.vfTerrainMat").generic_string();
        const std::string sand = fixture.fileBesideTerrain("sand.vfTerrainMat").generic_string();
        for (const std::string& path : {rock, sand})
            asset::AssetDatabase::instance().registerAsset(path, resource::AssetType::TerrainMaterial);
        const auto count = [&](const std::string& path)
        { return lifecycle.getAssetEntry(asset::AssetRef::fromPath(path).getGUID()).refCount; };
        const auto setMaterial = [&](services::EntityHandle terrain, const std::string& path)
        {
            events::terrain::SetTerrainMaterialPathCommand material;
            material.terrainEntity = terrain;
            material.materialPath = path;
            dispatcher.execute(material);
        };

        // Edits.
        const services::EntityHandle written = fixture.createTerrain();
        setMaterial(written, rock);
        setMaterial(written, rock);
        CHECK(count(rock) == 1);
        setMaterial(written, sand);
        CHECK(count(rock) == 0);
        CHECK(count(sand) == 1);
        setMaterial(written, rock);

        // The weight maps bring their material along.
        events::terrain::SaveWeightMapsCommand saveWeights;
        saveWeights.terrainEntity = written;
        saveWeights.path = fixture.fileBesideTerrain("hills.vfWeights").generic_string();
        REQUIRE(dispatcher.execute(saveWeights));
        setMaterial(written, sand);
        events::terrain::LoadWeightMapsCommand loadWeights;
        loadWeights.terrainEntity = written;
        loadWeights.path = saveWeights.path;
        REQUIRE(dispatcher.execute(loadWeights));
        CHECK(count(rock) == 1);
        CHECK(count(sand) == 0);

        fixture.saveTerrain(written);
        REQUIRE(fixture.service.deleteTerrain(written));
        CHECK(count(rock) == 0);

        // Created with a material, then changed twice. Another user keeps its own reference.
        lifecycle.acquire(asset::AssetRef::fromPath(rock).getGUID(), resource::AssetType::TerrainMaterial);
        services::TerrainCreationData creation;
        creation.tilesX = 1;
        creation.tilesZ = 1;
        creation.worldTileSize = 32.0f;
        creation.terrainMaterialPath = rock;
        const services::EntityHandle created = fixture.service.createTerrain(creation);
        CHECK(count(rock) == 2);
        setMaterial(created, sand);
        CHECK(count(rock) == 1);
        setMaterial(created, "");
        CHECK(count(sand) == 0);
        REQUIRE(fixture.service.deleteTerrain(created));

        // Loaded from the editor. The first edit took the reference of the other user.
        const services::EntityHandle opened = fixture.loadTerrain();
        CHECK(count(rock) == 2);
        setMaterial(opened, sand);
        CHECK(count(rock) == 1);
        CHECK(count(sand) == 1);
        REQUIRE(fixture.service.deleteTerrain(opened));
        CHECK(count(sand) == 0);

        // With a scene: SceneLoadedNotification counts every entity afterwards.
        scene::EntityRegistry::setSceneTransitioning(true);
        const services::EntityHandle inScene = fixture.loadTerrain();
        const uint32_t whileLoading = count(rock);
        REQUIRE(fixture.service.deleteTerrain(inScene));
        scene::EntityRegistry::setSceneTransitioning(false);
        CHECK(whileLoading == 1);
        CHECK(count(rock) == 1);
        lifecycle.release(asset::AssetRef::fromPath(rock).getGUID());
    }

    TEST_CASE("terrain_world_mode: a save keeps plant files that were locked when their tile was loaded")
    {
        TerrainWorldFixture fixture;
        services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        const PlantPaths files = fixture.plantFiles();
        const std::array<std::string, 2> saved = {bytesOf(files[0]), bytesOf(files[1])};

        SUBCASE("the terrain loads")
        {
            REQUIRE(fixture.service.deleteTerrain(terrain));
            const PlantLocks locks(files);
            terrain = fixture.loadTerrain();
        }
        SUBCASE("the tile streams in")
        {
            fixture.openWorld();
            fixture.unloadTile(0, 0);
            const PlantLocks locks(files);
            fixture.activateSector({0, 0});
            fixture.tick();
        }
        REQUIRE(fixture.hasTile(0, 0));
        TerrainWorldFixture::checkPlants(0, 0, 0);

        fixture.saveTerrain(terrain); // took the tile for an empty one and removed its files
        for (std::size_t i = 0; i < files.size(); ++i)
            CHECK(bytesOf(files[i]) == saved[i]);

        TerrainWorldFixture::plant(0, 0); // reads the files first
        TerrainWorldFixture::checkPlants(0, 0, 2);
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.deleteTerrain(terrain));
        fixture.closeWorld();
        fixture.loadTerrain();
        TerrainWorldFixture::checkPlants(0, 0, 2);
    }

    TEST_CASE("terrain_world_mode: a tile that was removed and added again has no plants")
    {
        TerrainWorldFixture fixture;
        services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.deleteTerrain(terrain));
        {
            const PlantLocks locks(fixture.plantFiles());
            terrain = fixture.loadTerrain();
        }

        REQUIRE(fixture.service.removeTile(terrain, 0, 0));
        REQUIRE(fixture.service.addTile(terrain, 0, 0));
        fixture.saveTerrain(terrain);
        for (const auto& path : fixture.plantFiles())
            CHECK_FALSE(std::filesystem::exists(path));
    }

    TEST_CASE("terrain_world_mode: undo gives a tile all of its plants, also when its files could not be read")
    {
        TerrainWorldFixture fixture;
        services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.deleteTerrain(terrain));
        {
            const PlantLocks locks(fixture.plantFiles());
            terrain = fixture.loadTerrain();
            TerrainWorldFixture::setVegetation(0, 0, 3);
            TerrainWorldFixture::setFoliage(0, 0, 3);
        }
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.deleteTerrain(terrain));
        fixture.loadTerrain();
        TerrainWorldFixture::checkPlants(0, 0, 3);
    }

    TEST_CASE("terrain_world_mode: Save As takes the plants of an unloaded tile along, or fails")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        const PlantPaths files = fixture.plantFiles();
        const PlantPaths copies = fixture.plantFiles("copy");
        const PlantPaths leftovers = fixture.plantFiles("copy", "tile_-1_0"); // of an older terrain with this name
        for (const auto& path : leftovers)
        {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path) << "old";
        }

        fixture.openWorld();
        fixture.unloadTile(0, 0);
        fixture.unloadTile(-1, 0); // has no plants
        {
            const PlantLocks locks(files);
            CHECK_FALSE(fixture.trySaveTerrain(terrain, "copy")); // reported success without these plants
            CHECK(fixture.isSaveDirty(terrain));
        }
        fixture.tick();
        REQUIRE_FALSE(fixture.hasTile(0, 0));

        REQUIRE(fixture.trySaveTerrain(terrain, "copy"));
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        for (std::size_t i = 0; i < files.size(); ++i)
        {
            CHECK_FALSE(bytesOf(copies[i]).empty());
            CHECK(bytesOf(copies[i]) == bytesOf(files[i]));
            CHECK_FALSE(std::filesystem::exists(leftovers[i]));
            std::filesystem::remove(files[i]);
        }

        fixture.tick();
        REQUIRE_FALSE(fixture.hasTile(0, 0));
        fixture.activateSector({0, 0});
        fixture.tick();
        TerrainWorldFixture::checkPlants(0, 0, 1); // from the copy
        CHECK_FALSE(fixture.isSaveDirty(terrain));
    }

    TEST_CASE("terrain_world_mode: a tile whose plants could not be copied keeps them in the old place")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        {
            const PlantLocks locks(fixture.plantFiles());
            REQUIRE_FALSE(fixture.trySaveTerrain(terrain, "copy"));
        }
        fixture.tick();
        REQUIRE_FALSE(fixture.hasTile(0, 0));

        fixture.activateSector({0, 0});
        fixture.tick();
        TerrainWorldFixture::checkPlants(0, 0, 1); // the new terrain has no file for them yet
        fixture.deactivateSector({0, 0});
        fixture.tick();
        CHECK(fixture.hasTile(0, 0)); // so they must not leave the memory either
        REQUIRE(fixture.trySaveTerrain(terrain, "copy"));
        for (const auto& path : fixture.plantFiles("copy"))
            CHECK(std::filesystem::exists(path));
    }

    TEST_CASE("terrain_world_mode: a tile stays loaded while no file holds its plants")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        const std::filesystem::path blockers[] = {fixture.fileBesideTerrain("copy_vegetation"),
                                                  fixture.fileBesideTerrain("copy_foliage")};
        for (const auto& path : blockers)
            std::ofstream(path) << "a file with the name of the folder";

        glm::vec3 camera{0.0f};
        SUBCASE("its sector unloads")
        {
            fixture.openWorld();
            CHECK_FALSE(fixture.trySaveTerrain(terrain, "copy"));
            fixture.deactivateSector({0, 0});
        }
        SUBCASE("the camera is far away")
        {
            TerrainWorldFixture::setStreaming(terrain);
            camera.x = 5000.0f;
            CHECK_FALSE(fixture.trySaveTerrain(terrain, "copy"));
        }
        CHECK(fixture.isSaveDirty(terrain));
        for (int frame = 0; frame < 3; ++frame)
            fixture.tick(camera);
        REQUIRE(fixture.hasTile(0, 0));
        TerrainWorldFixture::checkPlants(0, 0, 1);

        for (const auto& path : blockers)
            std::filesystem::remove(path);
        REQUIRE(fixture.trySaveTerrain(terrain, "copy"));
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        for (const auto& path : fixture.plantFiles("copy"))
            CHECK(std::filesystem::exists(path));
        fixture.tick(camera);
        fixture.tick(camera);
        CHECK_FALSE(fixture.hasTile(0, 0));
    }

    TEST_CASE("terrain_world_mode: an incremental save leaves an unloaded tile and its plant files alone")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::plant(-1, 0);
        fixture.saveTerrain(terrain);
        const PlantPaths files = fixture.plantFiles();
        const std::array<std::string, 2> saved = {bytesOf(files[0]), bytesOf(files[1])};
        fixture.openWorld();
        fixture.unloadTile(0, 0);

        events::EventDispatcher::instance().registerCommandHandler<events::undoredo::PushUndoableCommand>(
            [](const events::undoredo::PushUndoableCommand&) {});
        events::terrainAuthoring::PaintTerrainLayerStrokeCommand paint;
        paint.points = {glm::vec2{-16.0f, 16.0f}}; // the middle of tile (-1, 0)
        paint.layerIndex = 1;
        const auto stroke = events::EventDispatcher::instance().execute(paint);
        REQUIRE_MESSAGE(stroke.tilesChanged == 1, stroke.message);

        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);
        CHECK_FALSE(fixture.hasTile(0, 0));
        for (std::size_t i = 0; i < files.size(); ++i)
            CHECK(bytesOf(files[i]) == saved[i]);
    }

    TEST_CASE("terrain_world_mode: changed plants mark the terrain as unsaved and keep their tile loaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        REQUIRE_FALSE(fixture.isSaveDirty(terrain));

        SUBCASE("painted") { TerrainWorldFixture::plant(0, 0); }
        SUBCASE("erased") { TerrainWorldFixture::eraseAllPlants(); }
        SUBCASE("vegetation, by undo or redo") { TerrainWorldFixture::setVegetation(0, 0, 3); }
        SUBCASE("foliage, by undo or redo") { TerrainWorldFixture::setFoliage(0, 0, 3); }

        CHECK(fixture.isSaveDirty(terrain));
        fixture.deactivateSector({0, 0});
        fixture.tick();
        CHECK(fixture.hasTile(0, 0)); // was unloaded with the changes

        fixture.saveTerrain(terrain);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0)); // its sector says nothing a second time
        CHECK(TerrainWorldFixture::pendingActions() == 0);
    }

    TEST_CASE("terrain_world_mode: the sector of a tile with changed plants closes, and only the last word counts")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        TerrainWorldFixture::plant(0, 0);

        bool stays = false;
        SUBCASE("it closes during the save")
        {
            fixture.saveUnderLock(terrain);
            fixture.deactivateSector({0, 0});
            fixture.tick();
            TerrainWorldFixture::unlockAfterSave();
        }
        SUBCASE("it closes and opens again before the save")
        {
            stays = true;
            fixture.deactivateSector({0, 0});
            fixture.tick();
            fixture.activateSector({0, 0});
            fixture.tick();
            fixture.saveTerrain(terrain);
        }
        SUBCASE("it opens again after the save")
        {
            stays = true;
            fixture.deactivateSector({0, 0});
            fixture.tick();
            fixture.saveTerrain(terrain);
            fixture.activateSector({0, 0});
        }
        SUBCASE("its plants change again before the next frame")
        {
            stays = true;
            fixture.deactivateSector({0, 0});
            fixture.tick();
            fixture.saveTerrain(terrain);
            TerrainWorldFixture::plant(0, 0);
        }
        SUBCASE("the world closes before the save")
        {
            stays = true;
            fixture.deactivateSector({0, 0});
            fixture.tick();
            fixture.closeWorld();
            fixture.saveTerrain(terrain);
        }
        for (int frame = 0; frame < 3; ++frame)
            fixture.tick();
        CHECK(fixture.hasTile(0, 0) == stays);
        CHECK(fixture.tileCount() == (stays ? 4 : 3));
        CHECK(TerrainWorldFixture::pendingActions() == 0);

        if (fixture.isSaveDirty(terrain)) // the plants that changed last: the tile still waits for its unload
        {
            fixture.saveTerrain(terrain);
            fixture.tick();
            CHECK_FALSE(fixture.hasTile(0, 0));
        }
    }

    TEST_CASE("terrain_world_mode: changed plants do not make an incremental save write heights")
    {
        const terrain::TerrainFileHeader header;
        terrain::TerrainFileCache cache("hills.vfTerrain", header, {});
        cache.markPlantsDirty({0, 0});
        CHECK(cache.isTileDirty({0, 0}));
        CHECK_FALSE(cache.isTileDirty({1, 0}));
        CHECK(cache.getDirtyCoords().empty());
        CHECK(cache.getDirtyCount() == 0);

        cache.markDirty({1, 0});
        cache.clearDirtyPlants();
        CHECK_FALSE(cache.isTileDirty({0, 0}));
        CHECK(cache.isTileDirty({1, 0}));
    }

    TEST_CASE("terrain_world_mode: no plants and no tiles change while a save runs")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::checkCanEditPlants(0, 0, true);

        TerrainWorldFixture::setSaveLock(true); // the thread of the save reads the same vectors
        TerrainWorldFixture::checkCanEditPlants(0, 0, false);
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::eraseAllPlants();
        CHECK_THROWS(TerrainWorldFixture::setVegetation(0, 0, 3)); // so that undo keeps its entry
        CHECK_THROWS(TerrainWorldFixture::setFoliage(0, 0, 3));
        CHECK_FALSE(fixture.service.addTile(terrain, 1, 0));
        CHECK_FALSE(fixture.service.removeTile(terrain, 0, 0));
        CHECK(fixture.tileCount() == 4);
        TerrainWorldFixture::checkPlants(0, 0, 1);

        events::terrain::BeginTerrainLoadCommand load; // would delete the terrain that is being saved
        load.path = fixture.terrainPath();
        const services::TerrainLoadOutcome refused = events::EventDispatcher::instance().execute(load);
        CHECK_FALSE(refused.loaded);
        CHECK_FALSE(refused.error.empty());
        CHECK(fixture.tileCount() == 4);
        CHECK(fixture.service.isSaveLocked());

        TerrainWorldFixture::setSaveLock(false);
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::checkPlants(0, 0, 2);
        CHECK(fixture.service.addTile(terrain, 1, 0));
    }

    TEST_CASE("terrain_world_mode: no weight maps and no material change while a save runs")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerCommandHandler<events::undoredo::PushUndoableCommand>(
            [](const events::undoredo::PushUndoableCommand&) {});
        events::terrainAuthoring::PaintTerrainLayerStrokeCommand paint;
        paint.points = {glm::vec2{16.0f, 16.0f}};
        paint.layerIndex = 1;
        REQUIRE(dispatcher.execute(paint).tilesChanged == 1);
        events::terrain::SaveWeightMapsCommand saveWeights;
        saveWeights.terrainEntity = terrain;
        saveWeights.path = fixture.fileBesideTerrain("hills.vfWeights").generic_string();
        REQUIRE(dispatcher.execute(saveWeights));
        fixture.saveTerrain(terrain);

        events::terrain::LoadWeightMapsCommand loadWeights;
        loadWeights.terrainEntity = terrain;
        loadWeights.path = saveWeights.path;
        events::terrain::SetTerrainMaterialPathCommand material;
        material.terrainEntity = terrain;
        material.materialPath = fixture.fileBesideTerrain("rock.vfTerrainMat").generic_string();
        asset::AssetDatabase::instance().registerAsset(material.materialPath, resource::AssetType::TerrainMaterial);

        TerrainWorldFixture::setSaveLock(true);
        CHECK_FALSE(dispatcher.execute(loadWeights));
        dispatcher.execute(material);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        TerrainWorldFixture::setSaveLock(false);
        CHECK(dispatcher.execute(loadWeights));
        dispatcher.execute(material);
        CHECK(fixture.isSaveDirty(terrain));
    }

    TEST_CASE("terrain_world_mode: undo and redo of the ground throw while a save runs")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        const std::vector<float> heights = fixture.tileAt(0, 0).heightData;
        auto& dispatcher = events::EventDispatcher::instance();

        fixture.saveUnderLock(terrain);
        // Undo keeps its entry when a command throws, so the user can repeat it after the save.
        const char* reason = "The terrain cannot be changed while a terrain save or load runs";
        CHECK_THROWS_WITH(fixture.sculpt(terrain, 0, 0, 0.5f), reason);
        CHECK_THROWS_WITH(dispatcher.execute(events::caveBrush::RestoreCaveStateCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.execute(events::splineTerrain::RestoreSplineWeightsCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.execute(events::splineTerrain::RemoveSplineHeightLayerCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::RestoreHeightLayerCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::SetSplineHeightLayerVisibleCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::MoveHeightLayerCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::SetHeightLayerNameCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::ApplySplineDeformCommand{}), reason);
        CHECK_THROWS_WITH(dispatcher.query(events::splineTerrain::ApplySplinePaintCommand{}), reason);
        fixture.service.releaseTileRAMData(fixture.tileAt(0, 0)); // the renderer, when the GPU memory is full
        CHECK(fixture.tileAt(0, 0).heightData == heights);
        TerrainWorldFixture::unlockAfterSave();

        // Was lost: the terrain counted as saved, and the file held the heights from before the undo.
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        fixture.sculpt(terrain, 0, 0, 0.5f);
        CHECK(fixture.tileAt(0, 0).heightData != heights);
        CHECK(fixture.isSaveDirty(terrain));
    }

    TEST_CASE("terrain_world_mode: no mesh is rebuilt while a save runs, nor in the frame after it")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        for (const auto& [x, z] : {std::pair{-1, -1}, std::pair{0, -1}, std::pair{-1, 0}, std::pair{0, 0}})
            fixture.sculpt(terrain, x, z, 0.02f * static_cast<float>(3 + 2 * x + z));
        fixture.tick();
        fixture.saveTerrain(terrain);
        const TileMesh whole = fixture.meshInFile(-1, 0);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        fixture.tick();
        REQUIRE_FALSE(sameSurface(fixture.tileAt(-1, 0).lodLevels, whole)); // the border has no neighbour now

        fixture.saveUnderLock(terrain);
        CHECK(sameSurface(fixture.meshInFile(-1, 0), whole)); // the save brought the neighbour back
        CHECK(sameSurface(fixture.meshInFile(0, 0), fixture.tileAt(0, 0).lodLevels));

        terrain::TerrainTile& neighbour = fixture.tileAt(-1, 0);
        markMesh(neighbour.lodLevels);
        neighbour.gpuDirtyLODMask = 0;
        neighbour.edgeSyncDirty = true; // what any change of a neighbour does
        neighbour.isDirty = true;
        neighbour.dirtyLODMask = 0xFF;
        fixture.tick();
        CHECK(isMarked(neighbour.lodLevels)); // the thread of the save reads it

        neighbour.edgeSyncDirty = false;
        neighbour.isDirty = false;
        neighbour.dirtyLODMask = 0;
        TerrainWorldFixture::unlockAfterSave();
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0));
        CHECK(isMarked(fixture.tileAt(-1, 0).lodLevels)); // rebuilding the border of a loaded area stalled this frame
        CHECK_FALSE(fixture.tileAt(-1, 0).hasAnyGPUDirtyLOD());

        fixture.unloadTile(-1, -1); // a later change builds the borders again
        CHECK_FALSE(isMarked(fixture.tileAt(-1, 0).lodLevels));
    }

    TEST_CASE("terrain_world_mode: a save writes the mesh of an edit that no frame has built yet")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        std::string name = "hills";
        SUBCASE("the first save") {}
        SUBCASE("a later one") { fixture.saveTerrain(terrain); }
        SUBCASE("the tile has just streamed in and has no mesh")
        {
            SUBCASE("saved into the same file") {}
            SUBCASE("Save As") { name = "copy"; }
            fixture.saveTerrain(terrain);
            fixture.openWorld();
            fixture.unloadTile(0, 0);
            REQUIRE(fixture.service.streamInTile(terrain, 0, 0));
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasAnyLODData());
        }
        fixture.sculpt(terrain, 0, 0, 0.03f);
        const auto highest = std::ranges::max(fixture.tileAt(0, 0).heightData);

        REQUIRE(fixture.trySaveTerrain(terrain, name)); // no frame since the edit
        const TileMesh written = fixture.meshInFile(0, 0, name);
        const auto& vertices = written[0].vertices;
        REQUIRE_FALSE(vertices.empty());
        const auto top = std::ranges::max(vertices, {}, [](const auto& vertex) { return vertex.position.y; });
        CHECK(top.position.y == doctest::Approx(highest).epsilon(0.01));
    }

    TEST_CASE("terrain_world_mode: a save right after another one, before any frame")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        fixture.saveUnderLock(terrain);
        TerrainWorldFixture::unlockAfterSave();
        REQUIRE(fixture.hasTile(0, 0)); // still there from the first save

        std::string name = "hills";
        SUBCASE("into the same file") {}
        SUBCASE("Save As") { name = "copy"; }
        REQUIRE(fixture.trySaveTerrain(terrain, name));
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0));
        CHECK(fixture.tilesInFile(name).size() == 4);

        fixture.closeWorld();
        REQUIRE(fixture.service.deleteTerrain(terrain));
        fixture.loadTerrain(name);
        CHECK(fixture.tileCount() == 4);
        TerrainWorldFixture::checkPlants(0, 0, 1);
    }

    TEST_CASE("terrain_world_mode: the first save gives the terrain its file on the main thread")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveUnderLock(terrain);
        CHECK_FALSE(fixture.service.prepareTileLoadContext(0, 0).valid); // the render thread may ask at any time

        SUBCASE("the terrain is still there")
        {
            TerrainWorldFixture::unlockAfterSave();
            CHECK(fixture.service.prepareTileLoadContext(0, 0).valid);
        }
        SUBCASE("the terrain was deleted during the save")
        {
            REQUIRE(fixture.service.deleteTerrain(terrain));
            TerrainWorldFixture::unlockAfterSave();
            CHECK_FALSE(fixture.service.prepareTileLoadContext(0, 0).valid);
        }
    }

    TEST_CASE("terrain_world_mode: a failed preparation in the editor writes nothing")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        TerrainWorldFixture::plant(-1, 0);
        const std::string leftover = fixture.terrainPath() + ".tmp";
        std::ofstream(leftover) << "left by a crash";

        services::TerrainSaveJob job;
        {
            const FileLock scanner(leftover);
            CHECK_FALSE(job.start(terrain, fixture.terrainPath()));
        }
        CHECK_FALSE(job.isRunning());
        CHECK_FALSE(fixture.service.isSaveLocked());
        CHECK(fixture.isSaveDirty(terrain));
        CHECK(fixture.tilesInFile().size() == 4); // the save went on and dropped the unloaded tile

        REQUIRE(job.start(terrain, fixture.terrainPath()));
        CHECK(fixture.service.isSaveLocked());
        CHECK(waitFor(job) == true);
        CHECK_FALSE(fixture.service.isSaveLocked());
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        CHECK(fixture.tilesInFile().size() == 4);
    }

    TEST_CASE("terrain_world_mode: a save does not need to read its file again")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);

        std::string name = "hills";
        SUBCASE("into the same file") {}
        SUBCASE("Save As") { name = "copy"; }
        {
            const UnreadableTerrain scanner(fixture.terrainPath(name));
            REQUIRE(fixture.trySaveWhole(terrain, name));
            CHECK_FALSE(fixture.isSaveDirty(terrain));
            CHECK(fixture.service.prepareTileLoadContext(0, 0).valid);
        }

        // The next save put the old places of the tiles into the new file, and no tile could be read any more.
        fixture.sculpt(terrain, 0, 0, TerrainWorldFixture::slopeOf({0, 0}));
        REQUIRE(fixture.trySaveTerrain(terrain, name));
        CHECK(fixture.wasIncremental);
        fixture.checkSlopesInFile(name);
    }

    TEST_CASE("terrain_world_mode: a save after the terrain material was renamed keeps every tile")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        const std::string oldFile = bytesOf(fixture.terrainPath());
        REQUIRE(terrain::TerrainSerializer::rewriteMaterialPath(fixture.terrainPath(), "", "a new name.vfTerrainMat"));

        std::string name = "hills";
        bool whole = false;
        SUBCASE("after an edit") { fixture.sculpt(terrain, -1, 0, TerrainWorldFixture::slopeOf({-1, 0})); }
        SUBCASE("after a change of plants") { TerrainWorldFixture::plant(-1, 0); }
        SUBCASE("a full save") { whole = true; }
        SUBCASE("Save As") { name = "copy"; }
        SUBCASE("Save As, after another program has put the old file back")
        {
            name = "copy";
            REQUIRE(fixture.service.prepareTileLoadContext(-1, 0).valid); // knows the new places by now
            fixture.writeTerrainFile(oldFile);
        }
        REQUIRE((whole ? fixture.trySaveWhole(terrain, name) : fixture.trySaveTerrain(terrain, name)));
        fixture.checkSlopesInFile(name);
    }

    TEST_CASE("terrain_world_mode: a tile that cannot be read is not saved as an empty one")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        TerrainWorldFixture::plant(-1, 0);

        const std::string intact = bytesOf(fixture.terrainPath());
        std::optional<UnreadableTerrain> scanner;
        std::string onDisk = intact;
        const auto damageTile = [&](const std::string& heightCount = "\xff\xff\xff\x7f")
        {
            onDisk.replace(fixture.entryInFile(0, 0).heightDataOffset, 4, heightCount);
            fixture.writeTerrainFile(onDisk);
        };
        SUBCASE("another program holds the file") { scanner.emplace(fixture.terrainPath()); }
        SUBCASE("the tile is damaged and not loaded") { damageTile(); }
        SUBCASE("the tile has too few heights") { damageTile(std::string("\x05\0\0\0", 4)); }
        SUBCASE("the tile is damaged and loaded")
        {
            damageTile();
            fixture.activateSector({0, 0});
            fixture.tick();
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasHeightData());
            events::terrain::RestoreStrokeStateCommand paint;
            paint.entityId = terrain.id;
            paint.tiles.resize(1);
            paint.tiles[0].kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Weights);
            CHECK_THROWS(events::EventDispatcher::instance().execute(paint)); // so that undo keeps its entry
        }
        CHECK_FALSE(fixture.trySaveWhole(terrain));
        CHECK(fixture.isSaveDirty(terrain));
        CHECK_FALSE(fixture.service.isSaveLocked());
        CHECK(bytesOf(fixture.terrainPath()) == onDisk);

        scanner.reset();
        fixture.writeTerrainFile(intact);
        REQUIRE(fixture.trySaveWhole(terrain));
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        fixture.checkSlopesInFile();
    }

    TEST_CASE("terrain_world_mode: tiles stream in from their new places after the terrain material was renamed")
    {
        // At the old places, some of these names gave tiles without any heights. They became flat, and the save wrote that.
        for (const std::size_t length : {25, 33, 34, 35, 36, 37})
        {
            CAPTURE(length);
            TerrainWorldFixture fixture;
            const services::EntityHandle terrain = fixture.createTerrain();
            fixture.sculptAndSaveAll(terrain);
            fixture.openWorld();
            for (const terrain::TileCoord& coord : {terrain::TileCoord{0, -1}, {-1, 0}, {0, 0}})
                fixture.unloadTile(coord.x, coord.z);
            REQUIRE(terrain::TerrainSerializer::rewriteMaterialPath(fixture.terrainPath(), "", std::string(length, 'm')));

            for (const terrain::TileCoord& coord : TerrainWorldFixture::allCoords)
                fixture.activateSector({coord.x, coord.z});
            fixture.tick();
            for (const terrain::TileCoord& coord : TerrainWorldFixture::allCoords)
            {
                const std::vector<float>& heights = fixture.tileAt(coord.x, coord.z).heightData;
                REQUIRE_FALSE(heights.empty());
                CHECK(heights.back() == doctest::Approx(TerrainWorldFixture::slopeOf(coord) *
                                                        static_cast<float>(heights.size() - 1)).epsilon(0.01));
            }

            // The renderer is another reader of the index, and follows by itself.
            REQUIRE(terrain::TerrainSerializer::rewriteMaterialPath(fixture.terrainPath(), std::string(length, 'm'),
                                                                     std::string(length + 5, 'n')));
            CHECK(fixture.service.prepareTileLoadContext(-1, -1).indexEntry == fixture.entryInFile(-1, -1));
            {
                const UnreadableTerrain scanner(fixture.terrainPath());
                CHECK(fixture.service.prepareTileLoadContext(-1, -1).valid); // one look at the file is enough
            }

            REQUIRE(fixture.trySaveWhole(terrain));
            fixture.checkSlopesInFile();
        }
    }

    TEST_CASE("terrain_world_mode: the renderer asks again for a tile whose file could not be read for a moment")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        REQUIRE(terrain::TerrainSerializer::rewriteMaterialPath(fixture.terrainPath(), "", "a new name.vfTerrainMat"));
        {
            const UnreadableTerrain scanner(fixture.terrainPath());
            const auto refused = fixture.service.prepareTileLoadContext(0, 0);
            CHECK_FALSE(refused.valid);
            CHECK(refused.askAgain);
        }

        auto context = fixture.service.prepareTileLoadContext(0, 0);
        CHECK(context.askAgain); // not every tile looks at the file again in every frame
        for (int i = 0; i < 500 && context.askAgain; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            context = fixture.service.prepareTileLoadContext(0, 0);
        }
        REQUIRE(context.valid);
        CHECK(context.indexEntry == fixture.entryInFile(0, 0));
    }

    TEST_CASE("terrain_world_mode: the renderer does not wait for a tile that no file holds")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        CHECK_FALSE(fixture.service.prepareTileLoadContext(0, 0).askAgain);
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.service.addTile(terrain, 1, 0));
        const auto context = fixture.service.prepareTileLoadContext(1, 0);
        CHECK_FALSE(context.valid);
        CHECK_FALSE(context.askAgain);
    }

    TEST_CASE("terrain_world_mode: no tile is read at its old place between the end of a save and its result")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        const terrain::TileIndexEntry before = fixture.entryInFile(-1, -1);
        fixture.saveUnderLock(terrain); // writes the whole file
        const terrain::TileIndexEntry after = fixture.entryInFile(-1, -1);
        REQUIRE_FALSE(after == before);

        const auto refused = fixture.service.prepareTileLoadContext(-1, -1);
        CHECK_FALSE(refused.valid);
        CHECK(refused.askAgain);
        TerrainWorldFixture::unlockAfterSave();
        CHECK(fixture.service.prepareTileLoadContext(-1, -1).indexEntry == after);
    }

    TEST_CASE("terrain_world_mode: a navmesh bake leaves a tile that cannot be read as it is")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        const auto bakeGeometry = []
        {
            return events::EventDispatcher::instance().query(events::terrain::GetTerrainBakeGeometryQuery{});
        };
        const auto bakedTiles = [&bakeGeometry] { return bakeGeometry().tileInfos.size(); };
        const auto wholeScene = []
        {
            services::SceneGeometrySources sources;
            sources.terrain = true;
            sources.staticMeshes = sources.colliders = sources.foliage = sources.obstacles = false;
            navigation::NavmeshInputGeometry geometry;
            services::SceneGeometryCollector(sources).collect(geometry);
            return geometry;
        };
        const int allVertices = wholeScene().getVertexCount();
        REQUIRE(allVertices > 0);
        CHECK(bakedTiles() == 4);
        CHECK(bakeGeometry().unreadableTiles.empty());
        for (terrain::TerrainTile* tile : fixture.service.getAllLoadedTiles())
            fixture.service.releaseTileRAMData(*tile);
        {
            const UnreadableTerrain scanner(fixture.terrainPath());
            const auto geometry = bakeGeometry();
            CHECK(geometry.tileInfos.empty());
            REQUIRE(geometry.unreadableTiles.size() == 4);
            for (const auto& unreadable : geometry.unreadableTiles)
            {
                const terrain::TerrainTile& tile = fixture.tileAt(unreadable.coordX, unreadable.coordZ);
                CHECK(unreadable.worldOrigin.x == tile.worldOrigin.x);
                CHECK(unreadable.worldOrigin.z == tile.worldOrigin.z);
                CHECK(unreadable.tileSize == tile.config.worldTileSize);
            }
            CHECK(wholeScene().unreadableTerrainTiles == 4);
        }
        CHECK(wholeScene().getVertexCount() == allVertices); // left out the tiles that were not in memory
        CHECK(wholeScene().unreadableTerrainTiles == 0);
        for (terrain::TerrainTile* tile : fixture.service.getAllLoadedTiles())
            fixture.service.releaseTileRAMData(*tile);
        REQUIRE(fixture.trySaveWhole(terrain)); // wrote flat ground over the good file
        fixture.checkSlopesInFile();
        CHECK(bakedTiles() == 4);
    }

    TEST_CASE("terrain_world_mode: a terrain that is all in memory replaces its damaged file")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        std::string bytes = bytesOf(fixture.terrainPath());
        bytes.replace(0, 4, "none");
        fixture.writeTerrainFile(bytes);

        fixture.sculpt(terrain, 0, 0, TerrainWorldFixture::slopeOf({0, 0}));
        REQUIRE(fixture.trySaveTerrain(terrain));
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        fixture.checkSlopesInFile();
    }

    TEST_CASE("terrain_world_mode: a terrain file that was renamed is needed for the tiles that are not loaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculptAndSaveAll(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);
        TerrainWorldFixture::plant(-1, 0);
        std::filesystem::rename(fixture.terrainPath(), fixture.terrainPath("renamed"));

        CHECK_FALSE(fixture.trySaveTerrain(terrain));
        CHECK_FALSE(fixture.trySaveTerrain(terrain, "copy"));
        CHECK_FALSE(std::filesystem::exists(fixture.terrainPath()));
        CHECK_FALSE(std::filesystem::exists(fixture.terrainPath("copy")));

        std::filesystem::rename(fixture.terrainPath("renamed"), fixture.terrainPath());
        REQUIRE(fixture.trySaveTerrain(terrain));
        fixture.checkSlopesInFile();
    }

    TEST_CASE("terrain_world_mode: a tile that is neither in memory nor in the file is not saved as an empty one")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        const std::string backup = bytesOf(fixture.terrainPath());
        REQUIRE(fixture.service.addTile(terrain, 1, 0));
        fixture.saveTerrain(terrain);

        fixture.service.releaseTileRAMData(fixture.tileAt(1, 0));
        REQUIRE_FALSE(fixture.tileAt(1, 0).hasHeightData());
        fixture.writeTerrainFile(backup);
        TerrainWorldFixture::plant(0, 0);
        CHECK_FALSE(fixture.trySaveTerrain(terrain));
        CHECK(bytesOf(fixture.terrainPath()) == backup);

        REQUIRE(fixture.service.removeTile(terrain, 1, 0));
        REQUIRE(fixture.trySaveTerrain(terrain));
        CHECK(fixture.tilesInFile().size() == 4);
    }

    TEST_CASE("terrain_world_mode: an error while the plants are written fails the save and nothing more")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        TerrainWorldFixture::plant(0, 0);
        fixture.deactivateSector({0, 0});
        fixture.sculpt(terrain, -1, -1, 0.02f);
        const std::vector<float> first = fixture.tileAt(-1, -1).heightData;

        std::vector<vegetation::BillboardPaletteEntry> palette(1);
        palette[0].texturePath = "grass\xff.vfImage"; // no UTF-8, so the JSON writer throws
        events::EventDispatcher::instance().registerQueryHandler<events::vegetation::GetBillboardPaletteQuery>(
            [&palette](const events::vegetation::GetBillboardPaletteQuery&) { return palette; });
        std::string name = "hills";
        SUBCASE("into the same file") {}
        SUBCASE("Save As") { name = "copy"; }
        CHECK_FALSE(fixture.trySaveTerrain(terrain, name));
        CHECK(fixture.isSaveDirty(terrain));
        CHECK_FALSE(fixture.service.isSaveLocked());
        fixture.tick();
        CHECK(fixture.hasTile(0, 0)); // nobody knows whether its plants are in the file

        palette[0].texturePath = "grass.vfImage";
        fixture.sculpt(terrain, -1, 0, 0.03f);
        const std::vector<float> second = fixture.tileAt(-1, 0).heightData;
        REQUIRE(fixture.trySaveTerrain(terrain, name)); // patches the file that the failed save has written
        CHECK(fixture.wasIncremental);
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0));
        fixture.closeWorld();
        REQUIRE(fixture.service.deleteTerrain(terrain));
        fixture.loadTerrain(name);
        CHECK(fixture.tileCount() == 4);
        TerrainWorldFixture::checkPlants(0, 0, 1);
        for (const terrain::TileIndexEntry& entry : fixture.tilesInFile(name))
        {
            std::vector<float> heights;
            REQUIRE(terrain::TerrainSerializer::readTileHeights(fixture.terrainPath(name), entry, heights));
            const bool isFirst = entry.coordX == -1 && entry.coordZ == -1;
            const bool isSecond = entry.coordX == -1 && entry.coordZ == 0;
            if (isFirst || isSecond)
                CHECK(std::ranges::max(heights) ==
                      doctest::Approx(std::ranges::max(isFirst ? first : second)).epsilon(0.01));
        }
    }

    TEST_CASE("terrain_world_mode: a tile that a save brought in unloads again, or gets its plants")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);

        fixture.saveUnderLock(terrain);
        REQUIRE(fixture.hasTile(0, 0));
        TerrainWorldFixture::checkPlants(0, 0, 0); // reading the files of all unloaded tiles froze the editor
        fixture.tick();
        CHECK(fixture.hasTile(0, 0)); // the save may still need it

        bool stays = true;
        std::size_t plants = 1;
        SUBCASE("its sector is still unloaded")
        {
            stays = false;
            plants = 0;
            TerrainWorldFixture::unlockAfterSave();
        }
        SUBCASE("its sector was loaded during the save")
        {
            fixture.loadedSectors = {{0, 0}};
            fixture.activateSector({0, 0}); // finds the tile in memory
            TerrainWorldFixture::unlockAfterSave();
        }
        SUBCASE("the world was closed during the save")
        {
            fixture.closeWorld();
            TerrainWorldFixture::unlockAfterSave();
        }
        SUBCASE("painted before the next frame")
        {
            plants = 2;
            TerrainWorldFixture::unlockAfterSave();
            TerrainWorldFixture::plant(0, 0);
        }
        fixture.tick();
        CHECK(fixture.hasTile(0, 0) == stays);
        TerrainWorldFixture::checkPlants(0, 0, plants);
        CHECK(TerrainWorldFixture::pendingActions() == 0);
        for (const auto& path : fixture.plantFiles())
            CHECK(std::filesystem::exists(path));

        if (plants == 2) // its sector is still unloaded, so it goes when the file holds the new plants
        {
            fixture.saveTerrain(terrain);
            fixture.tick();
            CHECK_FALSE(fixture.hasTile(0, 0));
        }
    }

    TEST_CASE("terrain_world_mode: the same without a world, where the camera decides which tiles are loaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainWorldFixture::plant(0, 0);
        TerrainWorldFixture::setStreaming(terrain);
        fixture.saveTerrain(terrain);
        const glm::vec3 away{5000.0f, 0.0f, 0.0f};
        for (int frame = 0; frame < 3; ++frame)
            fixture.tick(away);
        REQUIRE(fixture.tileCount() == 0);

        fixture.saveUnderLock(terrain);
        REQUIRE(fixture.tileCount() == 4);
        TerrainWorldFixture::checkPlants(0, 0, 0);

        SUBCASE("the camera is still far away")
        {
            TerrainWorldFixture::unlockAfterSave();
            fixture.tick(away);
            CHECK(fixture.tileCount() == 0);
        }
        SUBCASE("streaming was switched off during the save")
        {
            events::terrain::SetTerrainStreamingEnabledCommand disable;
            disable.terrainEntity = terrain;
            disable.enabled = false;
            events::EventDispatcher::instance().execute(disable);
            TerrainWorldFixture::unlockAfterSave();
            fixture.tick(away);
            CHECK(fixture.tileCount() == 4);
            TerrainWorldFixture::checkPlants(0, 0, 1);
        }
        SUBCASE("the user loads all tiles before the next frame")
        {
            TerrainWorldFixture::unlockAfterSave();
            events::terrain::LoadAllTilesCommand loadAll;
            loadAll.terrainEntity = terrain;
            events::EventDispatcher::instance().execute(loadAll);
            fixture.tick(away);
            CHECK(fixture.tileCount() == 4);
            TerrainWorldFixture::checkPlants(0, 0, 1);
        }
        for (const auto& path : fixture.plantFiles())
            CHECK(std::filesystem::exists(path));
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

    TEST_CASE("terrain_world_mode: a destroyed service hears nothing of the world (VK-1953)")
    {
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        int asked = 0;
        dispatcher.registerQueryHandler<events::world::IsWorldModeQuery>(
            [&asked](const events::world::IsWorldModeQuery&)
            {
                ++asked;
                return false;
            });
        {
            services::TerrainService service{std::make_shared<scene::SceneGraphSystem>()};
            service.registerEventHandlers();
            dispatcher.publish(events::world::WorldLoadedNotification{});
            REQUIRE(asked > 0);
        }

        // A subscription left behind would write into the destroyed service. Only the first one shows here.
        asked = 0;
        dispatcher.publish(events::world::WorldLoadedNotification{});
        dispatcher.publish(events::world::WorldClosedNotification{});
        dispatcher.publish(events::world::SectorActivatedNotification{});
        dispatcher.publish(events::world::SectorDeactivatedNotification{});
        CHECK(asked == 0);
        dispatcher.clear();
    }
}
