// VK-1978 -- Play and Stop: a terrain with unsaved work stays in memory and loses only what the game did to it. Every other
// terrain is read from its file again.
//
// The real services for the editor mode, the scene files and the terrain, and real files. CPU-only.

#include <doctest.h>

#include "test_scene_stubs.hpp"

#include "data/EntityConversion.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/foliage/FoliageEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/scripting/ScriptingEvents.hpp"
#include "events/terrain/SplineTerrainEvents.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainRuntimeEditEvents.hpp"
#include "events/vegetation/GrassEvents.hpp"
#include "impl/editor/EditorModeServiceImpl.hpp"
#include "impl/scene/ScenePersistenceService.hpp"
#include "impl/scene/TerrainPlayRules.hpp"
#include <components/Components.hpp>
#include <foliage/FoliageSerializer.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <threading/JobSystem.hpp>
#include <vegetation/ScatterProfileSerialization.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_terrain_fixture.hpp"

using namespace terrain_test;

namespace
{
    events::EventDispatcher& bus() { return events::EventDispatcher::instance(); }

    // What the tile holds of the ground.
    struct Ground
    {
        std::vector<float> heights;
        std::vector<float> weights;
        std::vector<uint8_t> holes;

        friend bool operator==(const Ground&, const Ground&) = default;
    };

    Ground groundOf(const terrain::TerrainTile& tile)
    {
        Ground ground{.heights = tile.heightData, .weights = {}, .holes = tile.holeMask};
        if (!tile.weightMap.isInitialized())
            return ground;
        for (uint8_t layer = 0; layer < terrain::MAX_TERRAIN_LAYERS; ++layer)
        {
            const uint8_t channel = tile.weightMap.findChannel(layer);
            if (channel >= terrain::WEIGHT_CHANNELS)
                continue;
            for (uint32_t z = 0; z < tile.weightMap.resolution; ++z)
            {
                for (uint32_t x = 0; x < tile.weightMap.resolution; ++x)
                    ground.weights.push_back(static_cast<float>(layer) + tile.weightMap.getWeight(channel, x, z));
            }
        }
        return ground;
    }

    std::vector<services::EntityHandle> terrainsInScene()
    {
        std::vector<services::EntityHandle> found;
        for (const entt::entity entity : scene::EntityRegistry::getRegistry().view<components::TerrainComponent>())
            found.push_back(services::internal::toHandle(entity));
        return found;
    }

    std::size_t tileEntitiesOf(services::EntityHandle terrain)
    {
        const auto children = scene::Entity(services::internal::fromHandle(terrain)).getChildren();
        return static_cast<std::size_t>(std::ranges::count_if(children, [](const scene::Entity& child)
        {
            return child.hasComponent<components::TerrainTileComponent>();
        }));
    }

    // The terrain fixture with the real Play, Stop, and load and save of a scene.
    struct PlayTerrainFixture : TerrainWorldFixture
    {
        PlayTerrainFixture()
        {
            scene::EntityRegistry::init();
            // newScene() clears only what is below its own root, not a terrain that an earlier test left behind.
            auto& registry = scene::EntityRegistry::getRegistry();
            const auto stray = registry.view<components::TerrainComponent>();
            registry.destroy(stray.begin(), stray.end());

            test_scene_stubs::stubSceneLoadCommands();
            persistence.registerEventHandlers(bus());
            mode.registerEventHandlers(); // after the stubs: it answers GetCurrentScenePathQuery itself
            bus().registerQueryHandler<events::scene::GetSelectedEntitiesQuery>(
                [](const events::scene::GetSelectedEntitiesQuery&) { return std::vector<services::EntityHandle>{}; });
            bus().registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    return std::nullopt;
                });
            REQUIRE(persistence.newScene());
        }

        ~PlayTerrainFixture() { persistence.newScene(); } // a load gives its terrains new entities

        void play() { mode.setMode(services::EditorMode::Play); }

        void stop()
        {
            mode.setMode(services::EditorMode::Edit);
            persistence.update();
        }

        [[nodiscard]] std::string scenePath(const std::string& name = "Level") const
        {
            return (folder / (name + ".vfScene")).generic_string();
        }

        void open(const std::string& path)
        {
            REQUIRE(persistence.loadScene(path));
            persistence.update();
        }

        services::EntityHandle onlyTerrain()
        {
            const auto found = terrainsInScene();
            REQUIRE(found.size() == 1);
            REQUIRE(service.getTerrainData(found[0]).has_value());
            return found[0];
        }

        // A load gives the terrain a new entity.
        [[nodiscard]] services::EntityHandle terrainOfFile(const std::string& name) const
        {
            const auto terrains = terrainsInScene();
            const auto found = std::ranges::find_if(terrains, [&](services::EntityHandle terrain)
            {
                return std::filesystem::path(service.getTerrainData(terrain)->savePath) == terrainPath(name);
            });
            REQUIRE(found != terrains.end());
            return *found;
        }

        [[nodiscard]] std::map<std::pair<int32_t, int32_t>, Ground> wholeGround()
        {
            std::map<std::pair<int32_t, int32_t>, Ground> tiles;
            for (const terrain::TerrainTile* tile : service.getAllLoadedTiles())
                tiles[{tile->coord.x, tile->coord.z}] = groundOf(*tile);
            return tiles;
        }

        services::ScenePersistenceService persistence{sceneGraph, nullptr};
        services::EditorModeServiceImpl mode{sceneGraph};
    };

    void changeStroke(services::EntityHandle terrain, events::terrain::StrokeTileState state)
    {
        events::terrain::RestoreStrokeStateCommand cmd;
        cmd.entityId = terrain.id;
        cmd.tiles.push_back(std::move(state));
        bus().execute(cmd);
    }

    // One hole in the middle of the tile (0, 0), as the undo of a stroke writes it.
    void punchHole(TerrainOps& ground, services::EntityHandle terrain)
    {
        events::terrain::StrokeTileState state;
        state.kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Holes);
        const uint32_t quads = ground.tileAt(0, 0).config.getVertexCount() - 1;
        state.holeMask.resize(static_cast<std::size_t>(quads) * quads);
        state.holeMask[static_cast<std::size_t>(quads / 2) * quads + quads / 2] = 1;
        changeStroke(terrain, std::move(state));
    }

    bool paintSpline(uint32_t layer)
    {
        events::splineTerrain::ApplySplinePaintCommand cmd;
        cmd.splineSamples = {glm::vec3(8.0f, 0.0f, 16.0f), glm::vec3(24.0f, 0.0f, 16.0f)};
        cmd.params.corridorWidth = 3.0f;
        cmd.params.falloffWidth = 1.0f;
        cmd.params.paintLayer = layer;
        cmd.params.ops = terrain::SplineOps::Paint;
        return bus().query(cmd);
    }

    bool layRoad(uint64_t id, float height)
    {
        events::splineTerrain::ApplySplineDeformCommand road;
        road.splineSamples = {glm::vec3(8.0f, height, 16.0f), glm::vec3(24.0f, height, 16.0f)};
        road.params.corridorWidth = 3.0f;
        road.params.falloffWidth = 1.0f;
        road.splineId = id;
        return bus().query(road);
    }

    // --- What a script of the game does ---

    // A tile that comes from the file has no heights before somebody asks for its ground.
    void askForGroundAt(const glm::vec2& position)
    {
        events::terrain::GetTerrainLayerWeightsBatchQuery query;
        query.positions = {position};
        bus().query(query);
    }

    uint32_t gameCrater(const glm::vec2& position)
    {
        events::terrainEdit::DeformTerrainCommand crater;
        crater.worldPosition = position;
        crater.radius = 5.0f;
        crater.amount = -3.0f;
        return bus().execute(crater);
    }

    uint32_t gamePaint(const glm::vec2& position)
    {
        events::terrainEdit::PaintTerrainLayerCommand paint;
        paint.worldPosition = position;
        paint.radius = 5.0f;
        paint.layerIndex = 2;
        return bus().execute(paint);
    }

    uint32_t gameHole(const glm::vec2& position, bool makeHole = true)
    {
        events::terrainEdit::SetTerrainHolesCommand holes;
        holes.worldPosition = position;
        holes.radius = 3.0f;
        holes.makeHole = makeHole;
        return bus().execute(holes);
    }

    std::vector<foliage::FoliageType> foliagePalette(const std::string& mesh)
    {
        std::vector<foliage::FoliageType> palette(1);
        palette[0].meshPath = mesh;
        return palette;
    }

    void setFoliagePalette(const std::string& mesh)
    {
        events::foliage::SetFoliagePaletteCommand cmd;
        cmd.palette = foliagePalette(mesh);
        bus().execute(cmd);
    }

    void setScatterProfile(const vegetation::ScatterProfile& profile)
    {
        events::foliage::SetFoliageScatterProfileCommand cmd;
        cmd.profile = profile;
        bus().execute(cmd);
    }

    // Without it a job is over before submit() returns.
    struct JobSystemScope
    {
        JobSystemScope() { threading::JobSystem::instance().init(4); }
        ~JobSystemScope() { threading::JobSystem::instance().shutdown(); }
    };

    bool beginCreation(int32_t tilesPerSide = 1)
    {
        events::terrain::BeginCreateTerrainCommand create;
        create.config.tilesX = tilesPerSide;
        create.config.tilesZ = tilesPerSide;
        return bus().execute(create);
    }

    services::TerrainCreationPollResult waitForCreation()
    {
        services::TerrainCreationPollResult created;
        const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        do
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            created = bus().execute(events::terrain::PollCreateTerrainCommand{});
        } while (created.inProgress && std::chrono::steady_clock::now() < end);
        return created;
    }

    std::string foliageMesh()
    {
        const auto palette = bus().query(events::foliage::GetFoliagePaletteQuery{});
        return palette.empty() ? std::string{} : palette[0].meshPath;
    }
}

TEST_SUITE("TerrainPlayRestore")
{
    TEST_CASE("terrain_play: what a terrain's file does not hold keeps the terrain in memory")
    {
        using services::TerrainUnsavedState;
        using services::mustOutlivePlay;
        CHECK_FALSE(mustOutlivePlay(TerrainUnsavedState{.fileExists = true}));
        CHECK(mustOutlivePlay(TerrainUnsavedState{.saveDirty = true, .fileExists = true}));
        CHECK(mustOutlivePlay(TerrainUnsavedState{.hasDirtyTiles = true, .fileExists = true}));
        CHECK(mustOutlivePlay(TerrainUnsavedState{.fileExists = false}));
        CHECK(mustOutlivePlay(TerrainUnsavedState{.fileExists = true, .ownsSurfaceMask = true}));
    }

    TEST_CASE("terrain_play: unsaved ground, plants and settings are still there after Stop, and the next save writes them")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.saveTerrain(terrain);
        REQUIRE(f.persistence.saveScene(f.scenePath()));

        f.sculpt(terrain, 0, 0, 0.05f);
        REQUIRE(paintSpline(3));
        punchHole(f, terrain);
        TerrainOps::plant(0, 0);
        TerrainOps::setStreaming(terrain);
        const auto before = f.wholeGround();

        f.play();
        SUBCASE("a game that leaves the scene alone") {}
        SUBCASE("a script deletes the terrain")
        {
            REQUIRE(f.service.deleteTerrain(terrain));
            REQUIRE(terrainsInScene().empty());
        }
        SUBCASE("a script deletes the entity")
        {
            events::scene::EntityDeletedNotification deleted;
            deleted.entity = terrain;
            bus().publish(deleted);
            scene::Entity entity(services::internal::fromHandle(terrain));
            f.sceneGraph->removeEntity(entity);
            REQUIRE(terrainsInScene().empty());
        }
        f.tick();
        f.stop();

        const services::EntityHandle restored = f.onlyTerrain();
        CHECK(f.wholeGround() == before);
        CHECK(tileEntitiesOf(restored) == 4);
        TerrainOps::checkPlants(0, 0, 1);
        TerrainOps::checkStreamingSettings(restored);
        CHECK(f.isSaveDirty(restored));

        f.saveTerrain(restored);
        CHECK(f.wasIncremental);
        std::vector<float> heights;
        REQUIRE(terrain::TerrainSerializer::readTileHeights(f.terrainPath(), f.entryInFile(0, 0), heights));
        REQUIRE_FALSE(heights.empty());
        CHECK(heights.back() == doctest::Approx(0.05f * static_cast<float>(heights.size() - 1)).epsilon(0.01));
        std::vector<uint8_t> holes;
        REQUIRE(terrain::TerrainSerializer::readTileHoleMask(f.terrainPath(), f.entryInFile(0, 0), holes));
        CHECK(holes == before.at({0, 0}).holes);
        for (const std::filesystem::path& plants : f.plantFiles())
            CHECK(std::filesystem::exists(plants));
    }

    TEST_CASE("terrain_play: a terrain that was never saved is still there after Stop")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.sculpt(terrain, 0, 0, 0.05f);
        const auto before = f.wholeGround();

        f.play();
        f.stop();

        const services::EntityHandle restored = f.onlyTerrain();
        CHECK(f.wholeGround() == before);
        CHECK(tileEntitiesOf(restored) == 4);
        f.saveTerrain(restored);
    }

    TEST_CASE("terrain_play: it lasts over more than one Play")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.saveTerrain(terrain);
        f.sculpt(terrain, 0, 0, 0.05f);
        const auto before = f.wholeGround();

        for (int run = 0; run < 2; ++run)
        {
            CAPTURE(run);
            f.play();
            REQUIRE(gameCrater({16.0f, 16.0f}) > 0);
            f.tick();
            f.stop();
            f.onlyTerrain();
            CHECK(f.wholeGround() == before);
        }
    }

    TEST_CASE("terrain_play: a terrain without unsaved work is read from its file")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.sculpt(terrain, 0, 0, 0.02f);
        f.saveTerrain(terrain);
        const std::string otherVersion = bytesOf(f.terrainPath());
        f.sculpt(terrain, 0, 0, 0.05f);
        f.saveTerrain(terrain);
        REQUIRE_FALSE(f.isSaveDirty(terrain));

        f.play();
        REQUIRE(gameCrater({16.0f, 16.0f}) > 0);
        f.tick();
        f.writeTerrainFile(otherVersion);
        f.stop();

        f.onlyTerrain();
        askForGroundAt({16.0f, 16.0f});
        const std::vector<float>& heights = f.tileAt(0, 0).heightData;
        REQUIRE_FALSE(heights.empty());
        CHECK(heights.back() == doctest::Approx(0.02f * static_cast<float>(heights.size() - 1)).epsilon(0.01));
    }

    TEST_CASE("terrain_play: Stop undoes what the game did to the ground, and nothing else")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        for (const terrain::TileCoord& coord : TerrainOps::allCoords)
            f.sculpt(terrain, coord.x, coord.z, TerrainOps::slopeOf(coord));

        bool hasRoad = false;
        SUBCASE("without a height layer") {}
        SUBCASE("with a road through the tile")
        {
            REQUIRE(layRoad(1, 5.0f));
            hasRoad = true;
        }
        f.tick();
        f.saveTerrain(terrain);
        punchHole(f, terrain); // the unsaved work, in the tile (0, 0)
        const auto entryBefore = f.entryInFile(-1, -1);
        const auto before = f.wholeGround();

        f.play();
        // In the corner of all four tiles, so that the seams reach the neighbours too, and in the middle of a tile.
        REQUIRE(gameCrater({0.5f, 0.5f}) == 4);
        REQUIRE(gameCrater({16.0f, 16.0f}) == 1);
        REQUIRE(gamePaint({0.5f, 0.5f}) > 0);
        REQUIRE(gameHole({0.5f, 0.5f}) > 0);
        REQUIRE(gameHole({16.0f, 16.0f}, false) > 0); // fills the hole of the user
        f.tick();
        const auto inPlay = f.wholeGround();
        for (const auto& [coord, tile] : before)
        {
            CAPTURE(coord.first);
            CAPTURE(coord.second);
            REQUIRE_FALSE(inPlay.at(coord) == tile);
        }
        f.stop();

        const services::EntityHandle restored = f.onlyTerrain();
        const auto after = f.wholeGround();
        REQUIRE(after.size() == before.size());
        for (const auto& [coord, tile] : before)
        {
            CAPTURE(coord.first);
            CAPTURE(coord.second);
            CHECK(after.at(coord).heights == tile.heights);
            CHECK(after.at(coord).weights == tile.weights);
            CHECK(after.at(coord).holes == tile.holes);
        }

        // Only the game wrote to this tile, so the next save leaves it where it is.
        f.saveTerrain(restored);
        CHECK(f.wasIncremental);
        if (!hasRoad) // a road that is composed again marks its tiles and their neighbours
            CHECK(f.entryInFile(-1, -1).heightDataOffset == entryBefore.heightDataOffset);
    }

    TEST_CASE("terrain_play: a tile that the renderer had released comes back from its file without the game's holes")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.sculpt(terrain, 0, 0, 0.05f);
        f.saveTerrain(terrain);
        const Ground inFile = groundOf(f.tileAt(0, 0));
        f.sculpt(terrain, -1, -1, 0.02f); // the unsaved work, in another tile
        f.service.releaseTileRAMData(f.tileAt(0, 0));
        REQUIRE_FALSE(f.tileAt(0, 0).hasHeightData());

        f.play();
        REQUIRE(gameHole({16.0f, 16.0f}) > 0);
        SUBCASE("it stays released") {}
        SUBCASE("its heights come back in Play, and the game digs")
        {
            f.tick();
            REQUIRE(f.tileAt(0, 0).hasHeightData());
            REQUIRE(gameCrater({16.0f, 16.0f}) > 0);
        }
        f.stop();
        f.onlyTerrain();

        const Ground after = groundOf(f.tileAt(0, 0));
        REQUIRE(after.heights.size() == inFile.heights.size());
        for (std::size_t i = 0; i < after.heights.size(); i += 97)
            CHECK(after.heights[i] == doctest::Approx(inFile.heights[i]).epsilon(0.01));
        CHECK(std::ranges::none_of(after.holes, [](uint8_t hole) { return hole != 0; }));
    }

    TEST_CASE("terrain_play: a script loads another scene with a terrain of its own")
    {
        PlayTerrainFixture f;
        const services::EntityHandle other = f.createTerrain();
        f.sculpt(other, 0, 0, 0.02f);
        REQUIRE(f.trySaveTerrain(other, "other"));
        REQUIRE(f.persistence.saveScene(f.scenePath("Other")));

        REQUIRE(f.persistence.newScene());
        const services::EntityHandle terrain = f.createTerrain();
        f.saveTerrain(terrain);
        REQUIRE(f.persistence.saveScene(f.scenePath()));
        f.sculpt(terrain, 0, 0, 0.05f);
        setFoliagePalette("meshes/edited.vfMesh");
        const auto before = f.wholeGround();
        const std::string otherBytes = bytesOf(f.terrainPath("other"));

        f.play();
        f.open(f.scenePath("Other"));
        f.onlyTerrain();
        REQUIRE_FALSE(f.wholeGround() == before);
        CHECK(foliageMesh().empty());
        askForGroundAt({16.0f, 16.0f});
        REQUIRE(gameCrater({16.0f, 16.0f}) > 0);
        f.tick();
        f.stop();

        const services::EntityHandle restored = f.onlyTerrain();
        CHECK(f.wholeGround() == before);
        CHECK(foliageMesh() == "meshes/edited.vfMesh");
        f.saveTerrain(restored);
        CHECK(bytesOf(f.terrainPath("other")) == otherBytes);
    }

    TEST_CASE("terrain_play: a saved terrain beside an unsaved one does not bring its old palettes")
    {
        PlayTerrainFixture f;
        const services::EntityHandle unsaved = f.createTerrain();
        const services::EntityHandle saved = f.createTerrain();
        setFoliagePalette("meshes/edited.vfMesh");
        vegetation::ScatterProfile profile;
        profile.globalSeed = 77;
        setScatterProfile(profile);
        f.saveTerrain(unsaved);
        REQUIRE(f.trySaveTerrain(saved, "second"));

        // Another version of the palette, as a file from version control.
        REQUIRE(foliage::FoliageSerializer::saveFoliagePalette(
            (f.fileBesideTerrain("second_foliage") / "foliage_palette.json").string(),
            foliagePalette("meshes/old.vfMesh")));
        f.sculpt(unsaved, 0, 0, 0.05f);
        REQUIRE(f.isSaveDirty(unsaved));
        REQUIRE_FALSE(f.isSaveDirty(saved));

        f.play();
        f.stop();

        CHECK(terrainsInScene().size() == 2);
        CHECK(foliageMesh() == "meshes/edited.vfMesh");
        CHECK(bus().query(events::foliage::GetFoliageScatterProfileQuery{}) == profile);

        // The next scene that is opened has its own palettes again.
        REQUIRE(f.persistence.saveScene(f.scenePath()));
        f.open(f.scenePath());
        CHECK(terrainsInScene().size() == 2);
    }

    TEST_CASE("terrain_play: a save after Stop keeps palette files that could not be read")
    {
        PlayTerrainFixture f;
        const services::EntityHandle unsaved = f.createTerrain();
        const services::EntityHandle saved = f.createTerrain();
        f.saveTerrain(unsaved);
        REQUIRE(f.trySaveTerrain(saved, "second"));

        const std::filesystem::path foliageFolder = f.fileBesideTerrain("second_foliage");
        std::filesystem::create_directories(foliageFolder);
        const std::array files{foliageFolder / "foliage_palette.json", foliageFolder / "foliage_scatter.json"};
        const std::string conflict = "<<<<<<< a merge conflict";
        for (const auto& file : files)
            std::ofstream(file, std::ios::binary) << conflict;

        f.sculpt(unsaved, 0, 0, 0.05f);
        f.play();
        f.stop();

        const services::EntityHandle second = f.terrainOfFile("second");
        f.sculpt(second, 0, 0, 0.03f);
        REQUIRE(f.trySaveTerrain(second, "second"));
        for (const auto& file : files)
            CHECK(bytesOf(file) == conflict);
    }

    TEST_CASE("terrain_play: palette files that were repaired meanwhile are read at Stop, and a save keeps them")
    {
        PlayTerrainFixture f;
        const services::EntityHandle first = f.createTerrain();
        const services::EntityHandle other = f.createTerrain();
        f.saveTerrain(first);
        REQUIRE(f.trySaveTerrain(other, "second"));
        REQUIRE(f.persistence.saveScene(f.scenePath()));

        const std::filesystem::path foliageFolder = f.fileBesideTerrain("second_foliage");
        std::filesystem::create_directories(foliageFolder);
        const std::string palette = (foliageFolder / "foliage_palette.json").string();
        const std::string scatter = (foliageFolder / "foliage_scatter.json").string();
        for (const std::string& file : {palette, scatter})
            std::ofstream(file, std::ios::binary) << "<<<<<<< a merge conflict";
        f.open(f.scenePath());
        REQUIRE(foliageMesh().empty());

        vegetation::ScatterProfile profile;
        profile.biomes.resize(1);
        REQUIRE(foliage::FoliageSerializer::saveFoliagePalette(palette, foliagePalette("meshes/oak.vfMesh")));
        REQUIRE(vegetation::saveScatterProfileFile(scatter, profile));
        f.sculpt(f.terrainOfFile("hills"), 0, 0, 0.05f);
        f.play();
        f.stop();
        CHECK(foliageMesh() == "meshes/oak.vfMesh");
        CHECK(bus().query(events::foliage::GetFoliageScatterProfileQuery{}) == profile);

        const services::EntityHandle second = f.terrainOfFile("second");
        f.sculpt(second, 0, 0, 0.03f);
        REQUIRE(f.trySaveTerrain(second, "second"));
        std::vector<foliage::FoliageType> paletteInFile;
        REQUIRE(foliage::FoliageSerializer::loadFoliagePalette(palette, paletteInFile));
        CHECK(paletteInFile == foliagePalette("meshes/oak.vfMesh"));
        vegetation::ScatterProfile profileInFile;
        REQUIRE(vegetation::loadScatterProfileFile(scatter, profileInFile));
        CHECK(profileInFile == profile);
    }

    TEST_CASE("terrain_play: palettes that the user emptied stay empty after Stop, although files still hold them")
    {
        PlayTerrainFixture f;
        const services::EntityHandle first = f.createTerrain();
        const services::EntityHandle other = f.createTerrain();
        vegetation::ScatterProfile profile;
        profile.rules.resize(1);
        setFoliagePalette("meshes/oak.vfMesh");
        setScatterProfile(profile);
        f.saveTerrain(first);
        REQUIRE(f.trySaveTerrain(other, "second"));
        REQUIRE(f.persistence.saveScene(f.scenePath()));

        std::vector<std::filesystem::path> files;
        for (const char* folder : {"hills_foliage", "second_foliage"})
        {
            for (const char* name : {"foliage_palette.json", "foliage_scatter.json"})
                files.push_back(f.fileBesideTerrain(folder) / name);
        }
        for (const auto& file : files)
            REQUIRE(std::filesystem::exists(file));

        bus().execute(events::foliage::SetFoliagePaletteCommand{});
        setScatterProfile({});
        SUBCASE("neither terrain is saved before Play") {}
        SUBCASE("one is") { REQUIRE(f.trySaveTerrain(other, "second")); }
        f.play();
        f.stop();
        CHECK(foliageMesh().empty());
        CHECK(bus().query(events::foliage::GetFoliageScatterProfileQuery{}) == vegetation::ScatterProfile{});

        f.saveTerrain(f.terrainOfFile("hills"));
        REQUIRE(f.trySaveTerrain(f.terrainOfFile("second"), "second"));
        for (const auto& file : files)
            CHECK_FALSE(std::filesystem::exists(file));
        f.open(f.scenePath());
        CHECK(foliageMesh().empty());
    }

    TEST_CASE("terrain_play: the surface mask survives, which no scene file holds")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        events::terrain::CreateSurfaceMaskCommand create;
        create.terrainEntity = terrain;
        create.resolution = 256;
        REQUIRE(bus().execute(create));
        f.saveTerrain(terrain);

        f.play();
        events::terrain::ClearSurfaceMaskCommand clear;
        clear.terrainEntity = terrain;
        bus().execute(clear); // refused in Play
        f.stop();

        events::terrain::HasSurfaceMaskQuery has;
        has.terrainEntity = f.onlyTerrain();
        CHECK(bus().query(has));
        CHECK(f.service.consumeSurfaceMaskAssignDirty());
        CHECK(f.service.consumeSurfaceMaskPixelsDirty());
    }

    TEST_CASE("terrain_play: no edit and no save in Play")
    {
        PlayTerrainFixture f;
        const services::EntityHandle terrain = f.createTerrain();
        f.saveTerrain(terrain);
        f.sculpt(terrain, 0, 0, 0.05f);
        const std::string inFile = bytesOf(f.terrainPath());
        const auto before = f.wholeGround();

        const auto checkNoSave = [&f, &inFile](services::EntityHandle entity)
        {
            CHECK_FALSE(f.trySaveTerrain(entity));
            CHECK_FALSE(f.trySaveWhole(entity));
            CHECK(bytesOf(f.terrainPath()) == inFile);
        };

        f.play();
        CHECK_THROWS_WITH(f.sculpt(terrain, 0, 0, 0.09f), "The terrain cannot be changed in Play");
        CHECK_THROWS(punchHole(f, terrain));
        TerrainOps::checkCanEditPlants(0, 0, false);
        events::terrain::AddTerrainTileCommand add;
        add.terrainEntity = terrain;
        add.tileX = 5;
        CHECK_FALSE(bus().execute(add));
        events::terrain::RemoveTerrainTileCommand remove;
        remove.terrainEntity = terrain;
        CHECK_FALSE(bus().execute(remove));
        TerrainOps::setStreaming(terrain);
        CHECK_FALSE(TerrainOps::isStreaming(terrain));
        CHECK(f.wholeGround() == before);
        checkNoSave(terrain);

        f.mode.setMode(services::EditorMode::Edit); // the scene of the game is still open until the restore
        checkNoSave(terrain);
        f.persistence.update();
        CHECK(f.trySaveTerrain(f.onlyTerrain()));
        TerrainOps::checkCanEditPlants(0, 0, true);
    }

    TEST_CASE("terrain_play: Play waits for a terrain save")
    {
        PlayTerrainFixture f;
        bus().registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [](const events::scripting::IsScriptsCompiledQuery&) { return true; });
        f.createTerrain();
        events::editor::SetEditorModeCommand play;
        play.mode = services::EditorMode::Play;

        TerrainOps::setSaveLock(true);
        bus().execute(play);
        CHECK_FALSE(f.mode.isPlayMode());

        TerrainOps::setSaveLock(false);
        bus().execute(play);
        CHECK(f.mode.isPlayMode());
        f.stop();
    }

    TEST_CASE("terrain_play: Play waits for a terrain that is being created")
    {
        PlayTerrainFixture f;
        bus().registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [](const events::scripting::IsScriptsCompiledQuery&) { return true; });
        events::editor::SetEditorModeCommand play;
        play.mode = services::EditorMode::Play;

        REQUIRE(beginCreation());
        bus().execute(play);
        CHECK_FALSE(f.mode.isPlayMode());
        REQUIRE(waitForCreation().result.has_value());

        bus().execute(play);
        CHECK(f.mode.isPlayMode());
        f.stop();
        f.onlyTerrain();
    }

    TEST_CASE("terrain_play: a terrain that is being created does not land in the next scene")
    {
        std::optional<JobSystemScope> jobs;
        PlayTerrainFixture f;
        REQUIRE(f.persistence.saveScene(f.scenePath("Empty")));
        SUBCASE("New Scene")
        {
            REQUIRE(beginCreation());
            REQUIRE(f.persistence.newScene());
        }
        SUBCASE("New Scene while the job runs")
        {
            jobs.emplace();
            REQUIRE(beginCreation(8));
            REQUIRE(f.persistence.newScene());
        }
        SUBCASE("Open Scene")
        {
            REQUIRE(beginCreation());
            f.open(f.scenePath("Empty"));
        }

        CHECK_FALSE(bus().query(events::terrainAuthoring::IsTerrainCreationPendingQuery{}));
        CHECK_FALSE(waitForCreation().result.has_value());
        CHECK(terrainsInScene().empty());

        // The next one does not wait for the job of the dropped one.
        REQUIRE(beginCreation());
        CHECK(waitForCreation().result.has_value());
        f.onlyTerrain();
    }

    // --- World mode. The world is closed when the terrain comes back, and opens later. ---

    TEST_CASE("terrain_play: in World mode the terrain has the tiles from before Play again")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.loadedSectors = {{0, 0}};
        fixture.openWorld();
        fixture.unloadTile(-1, -1);
        fixture.sculpt(terrain, 0, 0, 0.05f); // the unsaved work
        const std::vector<float> heights = fixture.tileAt(0, 0).heightData;

        bus().execute(events::terrain::KeepUnsavedTerrainCommand{});
        fixture.activateSector({-1, -1});
        fixture.tick();
        REQUIRE(fixture.hasTile(-1, -1)); // the player walked there
        fixture.unloadTile(-1, 0);

        // Stop. The entity of the terrain stays the same one here.
        fixture.worldMode = false;
        bus().publish(events::scene::SceneClearedNotification{});
        REQUIRE(fixture.tileCount() == 0);
        const auto taken = bus().execute(events::terrain::TakeBackUnsavedTerrainCommand{});
        REQUIRE(taken == std::vector<services::EntityHandle>{terrain});
        CHECK(fixture.tileCount() == 3);

        fixture.openWorld();
        CHECK(TerrainOps::pendingActions() == 2);
        for (int frame = 0; frame < 3; ++frame)
            fixture.tick();
        CHECK_FALSE(fixture.hasTile(-1, -1));
        CHECK(fixture.hasTile(-1, 0));
        CHECK(fixture.hasTile(0, -1)); // in no loaded sector, but it was there
        CHECK(fixture.tileAt(0, 0).heightData == heights);

        // A world that opens later, or changes its grid, says so too.
        fixture.activateSector({-1, -1});
        fixture.tick();
        REQUIRE(fixture.hasTile(-1, -1));
        fixture.openWorld();
        CHECK(TerrainOps::pendingActions() == 0);
    }

    TEST_CASE("terrain_play: a loaded sector keeps the tile that came in during Play")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(-1, -1);
        fixture.sculpt(terrain, 0, 0, 0.05f);

        bus().execute(events::terrain::KeepUnsavedTerrainCommand{});
        fixture.activateSector({-1, -1});
        fixture.tick();
        REQUIRE(fixture.hasTile(-1, -1));

        fixture.worldMode = false;
        bus().publish(events::scene::SceneClearedNotification{});
        REQUIRE(bus().execute(events::terrain::TakeBackUnsavedTerrainCommand{}).size() == 1);
        fixture.loadedSectors = {{-1, -1}};
        fixture.openWorld();
        CHECK(TerrainOps::pendingActions() == 0);
        fixture.tick();
        CHECK(fixture.tileCount() == 4);
    }
}
