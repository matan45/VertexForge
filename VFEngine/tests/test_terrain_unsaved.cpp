// VK-1977 -- unsaved terrain: every edit marks the terrain and each tile that the next save must write, an undo reaches a
// tile that is not loaded, and the thread of a save works from copies, so that the terrain may go away meanwhile.
//
// A real TerrainService and real files. CPU-only.

#include <doctest.h>

#include "data/EntityConversion.hpp"
#include "events/editor/SculptModeEvents.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/foliage/FoliageEvents.hpp"
#include "events/physics/PhysicsEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/terrain/BrushEvents.hpp"
#include "events/terrain/CaveBrushEvents.hpp"
#include "events/terrain/HoleBrushEvents.hpp"
#include "events/terrain/HoleModeEvents.hpp"
#include "events/terrain/SplineTerrainEvents.hpp"
#include "events/terrain/SplineTerrainUndoEvents.hpp"
#include "events/terrain/TerrainRuntimeEditEvents.hpp"
#include "events/vegetation/GrassEvents.hpp"
#include "impl/vegetation/VegetationBrushServiceImpl.hpp"
#include <components/Components.hpp>
#include <foliage/FoliageSerializer.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <terrain/TerrainSaveFaultInjection.hpp>
#include <vegetation/VegetationSerializer.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_terrain_fixture.hpp"

using namespace terrain_test;

namespace
{
    events::EventDispatcher& bus() { return events::EventDispatcher::instance(); }

    // Holds the thread of an incremental save for a moment at the first tile that it writes.
    class SlowWrite
    {
    public:
        SlowWrite()
        {
            terrain::setTerrainSaveFaultInjector([this](terrain::TerrainSaveStage stage) -> terrain::TerrainSaveFault
            {
                if (stage == terrain::TerrainSaveStage::PayloadAppend && !writing.exchange(true))
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                return {};
            });
        }
        ~SlowWrite() { terrain::resetTerrainSaveFaultInjector(); }
        SlowWrite(const SlowWrite&) = delete;
        SlowWrite& operator=(const SlowWrite&) = delete;

        void waitUntilWriting() const
        {
            const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            while (!writing && std::chrono::steady_clock::now() < end)
                std::this_thread::yield();
            REQUIRE(writing);
        }

    private:
        std::atomic<bool> writing{false};
    };

    std::vector<foliage::FoliageType> foliagePalette(const std::string& mesh)
    {
        std::vector<foliage::FoliageType> palette(1);
        palette[0].meshPath = mesh;
        return palette;
    }

    void setFoliagePalette(std::vector<foliage::FoliageType> palette)
    {
        events::foliage::SetFoliagePaletteCommand cmd;
        cmd.palette = std::move(palette);
        bus().execute(cmd);
    }

    void setScatterProfile(vegetation::ScatterProfile profile)
    {
        events::foliage::SetFoliageScatterProfileCommand cmd;
        cmd.profile = std::move(profile);
        bus().execute(cmd);
    }

    void setBillboardPalette(std::vector<vegetation::BillboardPaletteEntry> entries)
    {
        events::vegetation::SetBillboardPaletteCommand cmd;
        cmd.entries = std::move(entries);
        bus().execute(cmd);
    }

    std::vector<vegetation::BillboardPaletteEntry> billboardPalette(const std::string& texture)
    {
        std::vector<vegetation::BillboardPaletteEntry> entries(1);
        entries[0].texturePath = texture;
        return entries;
    }

    std::filesystem::path foliagePaletteFile(const TerrainOps& terrain)
    {
        return terrain.fileBesideTerrain("hills_foliage") / "foliage_palette.json";
    }

    std::vector<foliage::FoliageType> foliagePaletteInFile(const TerrainOps& terrain)
    {
        std::vector<foliage::FoliageType> palette;
        REQUIRE(foliage::FoliageSerializer::loadFoliagePalette(foliagePaletteFile(terrain).string(), palette));
        return palette;
    }

    float lastHeightInFile(const TerrainOps& terrain, int32_t x, int32_t z)
    {
        std::vector<float> heights;
        REQUIRE(terrain::TerrainSerializer::readTileHeights(terrain.terrainPath(), terrain.entryInFile(x, z), heights));
        REQUIRE_FALSE(heights.empty());
        return heights.back();
    }

    std::vector<uint8_t> holesInFile(const TerrainOps& terrain, int32_t x, int32_t z)
    {
        std::vector<uint8_t> holes;
        terrain::TerrainSerializer::readTileHoleMask(terrain.terrainPath(), terrain.entryInFile(x, z), holes);
        return holes;
    }

    // Of one palette layer in the middle of a tile. 0 when the tile has no channel for the layer.
    float weightInTheMiddle(const terrain::TileWeightMapData& weights, uint8_t layer)
    {
        REQUIRE(weights.isInitialized());
        const uint8_t channel = weights.findChannel(layer);
        return channel < 8 ? weights.getWeight(channel, weights.resolution / 2, weights.resolution / 2) : 0.0f;
    }

    float weightInFile(const TerrainOps& terrain, int32_t x, int32_t z, uint8_t layer)
    {
        terrain::TileWeightMapData weights;
        REQUIRE(terrain::TerrainSerializer::readTileWeights(terrain.terrainPath(), terrain.entryInFile(x, z), weights));
        return weightInTheMiddle(weights, layer);
    }

    // Through the middle of the tile (0, 0), and nowhere near its border.
    std::vector<glm::vec3> lineInTileZeroZero()
    {
        return {glm::vec3(8.0f, 0.0f, 16.0f), glm::vec3(24.0f, 0.0f, 16.0f)};
    }

    bool paintSpline(uint32_t layer)
    {
        events::splineTerrain::ApplySplinePaintCommand cmd;
        cmd.splineSamples = lineInTileZeroZero();
        cmd.params.corridorWidth = 3.0f;
        cmd.params.falloffWidth = 1.0f;
        cmd.params.paintLayer = layer;
        cmd.params.ops = terrain::SplineOps::Paint;
        return bus().query(cmd);
    }

    events::terrain::StrokeTileState heightsState(TerrainOps& terrain, int32_t x, int32_t z, float slope)
    {
        events::terrain::StrokeTileState state;
        state.tileX = x;
        state.tileZ = z;
        state.kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Heights);
        state.heightData.resize(terrain.tileAt(-1, -1).heightData.size());
        REQUIRE_FALSE(state.heightData.empty());
        for (std::size_t i = 0; i < state.heightData.size(); ++i)
            state.heightData[i] = slope * static_cast<float>(i);
        return state;
    }

    void restoreStroke(services::EntityHandle terrain, std::vector<events::terrain::StrokeTileState> tiles)
    {
        events::terrain::RestoreStrokeStateCommand cmd;
        cmd.entityId = terrain.id;
        cmd.tiles = std::move(tiles);
        bus().execute(cmd);
    }

    // In the place of the editor's tool modes, whose services a CPU test does not have.
    void useHoleBrush(services::EntityHandle terrain, float radius)
    {
        bus().registerQueryHandler<events::hole::GetHoleTargetEntityQuery>(
            [terrain](const events::hole::GetHoleTargetEntityQuery&) -> std::optional<services::EntityHandle>
            {
                return terrain;
            });
        bus().registerQueryHandler<events::holeBrush::GetHoleBrushParamsQuery>(
            [radius](const events::holeBrush::GetHoleBrushParamsQuery&)
            {
                terrain::HoleBrushParams params;
                params.radius = radius;
                params.falloff = terrain::BrushFalloff::Constant;
                return params;
            });
    }

    void useRampBrush(services::EntityHandle terrain)
    {
        bus().registerQueryHandler<events::sculpt::GetSculptTargetEntityQuery>(
            [terrain](const events::sculpt::GetSculptTargetEntityQuery&) -> std::optional<services::EntityHandle>
            {
                return terrain;
            });
        bus().registerQueryHandler<events::brush::GetBrushTypeQuery>(
            [](const events::brush::GetBrushTypeQuery&) { return terrain::BrushType::Ramp; });
        bus().registerQueryHandler<events::brush::GetBrushParamsQuery>(
            [](const events::brush::GetBrushParamsQuery&) { return terrain::BrushParams{}; });
        bus().registerQueryHandler<events::brush::GetStampDataQuery>(
            [](const events::brush::GetStampDataQuery&) { return std::shared_ptr<terrain::HeightmapData>{}; });
        bus().registerCommandHandler<events::undoredo::PushUndoableCommand>(
            [](const events::undoredo::PushUndoableCommand&) {});
    }

    void clickBrush(const glm::vec3& position)
    {
        events::brush::ApplyBrushCommand cmd;
        cmd.worldPosition = position;
        cmd.deltaTime = 1.0f / 60.0f;
        cmd.isFirstApplication = true;
        bus().execute(cmd);
    }

    entt::entity entityOf(services::EntityHandle handle) { return services::internal::fromHandle(handle); }

    void removeFromScene(TerrainWorldFixture& fixture, services::EntityHandle handle)
    {
        scene::Entity entity(entityOf(handle));
        fixture.sceneGraph->removeEntity(entity);
    }
}

TEST_SUITE("TerrainUnsaved")
{
    // --- The thread of a save ---

    TEST_CASE("terrain_unsaved: a terrain that goes away during its save is still written to the end")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        for (const terrain::TileCoord& coord : TerrainOps::allCoords)
            fixture.sculpt(terrain, coord.x, coord.z, TerrainOps::slopeOf(coord));

        SlowWrite slowWrite;
        services::TerrainSaveJob job;
        REQUIRE(job.start(terrain, fixture.terrainPath()));
        slowWrite.waitUntilWriting();

        SUBCASE("deleted")
        {
            CHECK(fixture.service.deleteTerrain(terrain));
        }
        SUBCASE("its entity deleted")
        {
            events::scene::EntityDeletedNotification deleted;
            deleted.entity = terrain;
            bus().publish(deleted);
            removeFromScene(fixture, terrain);
        }
        SUBCASE("its scene cleared")
        {
            bus().publish(events::scene::SceneClearedNotification{});
            removeFromScene(fixture, terrain);
        }

        CHECK(fixture.tileCount() == 0);
        CHECK(waitFor(job) == true);
        CHECK_FALSE(fixture.service.isSaveLocked());
        fixture.checkSlopesInFile();
    }

    TEST_CASE("terrain_unsaved: a prepared save that never writes holds up nobody once the lock is gone")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::setSaveLock(true);
        events::terrain::PrepareTerrainSaveCommand prepare;
        prepare.terrainEntity = terrain;
        REQUIRE(bus().execute(prepare));
        TerrainOps::unlockAfterSave();

        CHECK(fixture.service.deleteTerrain(terrain)); // would wait for ever
        CHECK_FALSE(std::filesystem::exists(fixture.terrainPath()));
    }

    TEST_CASE("terrain_unsaved: a save writes the state of its preparation, and what changed since stays unsaved")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        setFoliagePalette(foliagePalette("before.vfMesh"));

        TerrainOps::setSaveLock(true);
        events::terrain::PrepareTerrainSaveCommand prepare;
        prepare.terrainEntity = terrain;
        REQUIRE(bus().execute(prepare));
        setFoliagePalette(foliagePalette("after.vfMesh"));
        TerrainOps::setStreaming(terrain);

        events::terrain::SaveTerrainCommand save;
        save.terrainEntity = terrain;
        save.path = fixture.terrainPath();
        REQUIRE(bus().execute(save));
        TerrainOps::unlockAfterSave();

        CHECK(foliagePaletteInFile(fixture) == foliagePalette("before.vfMesh"));
        CHECK(fixture.isSaveDirty(terrain));

        fixture.saveTerrain(terrain);
        CHECK(foliagePaletteInFile(fixture) == foliagePalette("after.vfMesh"));
        CHECK_FALSE(fixture.isSaveDirty(terrain));

        fixture.service.deleteTerrain(terrain);
        TerrainOps::checkStreamingSettings(fixture.loadTerrain());
    }

    // The order of the Create Terrain window.
    TEST_CASE("terrain_unsaved: a new terrain with streaming is saved, streaming included, by its first save")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::setStreaming(terrain);
        fixture.tick(glm::vec3{5000.0f, 0.0f, 0.0f});
        CHECK(fixture.tileCount() == 4); // no file holds them yet
        fixture.saveTerrain(terrain);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        fixture.service.deleteTerrain(terrain);
        TerrainOps::checkStreamingSettings(fixture.loadTerrain());
    }

    TEST_CASE("terrain_unsaved: a write without a preparation saves nothing")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        events::terrain::SaveTerrainCommand save;
        save.terrainEntity = terrain;
        save.path = fixture.terrainPath();
        CHECK_FALSE(bus().execute(save));
        CHECK_FALSE(std::filesystem::exists(fixture.terrainPath()));
    }

    TEST_CASE("terrain_unsaved: a save of the edited tiles never drops the others, whatever happened to the file")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        const std::string backup = bytesOf(fixture.terrainPath()); // flat ground
        fixture.sculptAndSaveAll(terrain);

        fixture.openWorld();
        fixture.unloadTile(0, 0);
        fixture.sculpt(terrain, -1, -1, TerrainOps::slopeOf({-1, -1}));

        TerrainOps::setSaveLock(true);
        events::terrain::PrepareTerrainSaveCommand prepare;
        prepare.terrainEntity = terrain;
        prepare.incremental = true;
        REQUIRE(bus().execute(prepare));

        SUBCASE("the terrain material was renamed, which moves the tiles")
        {
            REQUIRE(terrain::TerrainSerializer::rewriteMaterialPath(fixture.terrainPath(), "", "new name.vfTerrainMat"));
        }
        SUBCASE("somebody put an older file in its place")
        {
            fixture.writeTerrainFile(backup);
        }
        const std::string bytes = bytesOf(fixture.terrainPath());

        // A reader follows the file meanwhile, in the cache that the save would share if it had no copy.
        CHECK(bus().query(events::terrain::GetTerrainBakeGeometryQuery{}).unreadableTiles.empty());

        events::terrain::SaveTerrainCommand save;
        save.terrainEntity = terrain;
        save.path = fixture.terrainPath();
        CHECK_FALSE(bus().execute(save));
        TerrainOps::unlockAfterSave();

        CHECK(bytesOf(fixture.terrainPath()) == bytes);
        CHECK(fixture.isSaveDirty(terrain));

        fixture.saveTerrain(terrain);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        CHECK(fixture.tilesInFile().size() == 4);
        CHECK(lastHeightInFile(fixture, -1, -1) > 0.0f);
    }

    // --- What marks the terrain as unsaved ---

    TEST_CASE("terrain_unsaved: a setting that changes marks the terrain, the same value again does not")
    {
        services::VegetationBrushServiceImpl vegetationBrush;
        TerrainWorldFixture fixture;
        vegetationBrush.registerEventHandlers();
        const services::EntityHandle terrain = fixture.createTerrain();
        scene::EntityRegistry::getRegistry().emplace<components::TerrainColliderComponent>(entityOf(terrain)).hasCollider =
            true;
        fixture.saveTerrain(terrain);
        REQUIRE_FALSE(fixture.isSaveDirty(terrain));

        std::function<void()> edit;
        SUBCASE("foliage palette") { edit = [] { setFoliagePalette(foliagePalette("oak.vfMesh")); }; }
        SUBCASE("foliage scatter profile")
        {
            edit = []
            {
                vegetation::ScatterProfile profile;
                profile.rules.resize(1);
                profile.globalSeed = 7;
                setScatterProfile(profile);
            };
        }
        SUBCASE("billboard palette") { edit = [] { setBillboardPalette(billboardPalette("grass.vfImage")); }; }
        SUBCASE("streaming") { edit = [terrain] { TerrainOps::setStreaming(terrain); }; }
        SUBCASE("streaming settings alone")
        {
            edit = [terrain]
            {
                events::terrain::SetTerrainStreamingConfigCommand config;
                config.terrainEntity = terrain;
                config.loadRadius = 100.0f;
                config.unloadRadius = 200.0f;
                bus().execute(config);
            };
        }
        SUBCASE("collider properties")
        {
            edit = [terrain]
            {
                events::terrain::SetTerrainColliderPropertiesCommand properties;
                properties.entity = terrain;
                properties.friction = 0.9f;
                bus().execute(properties);
            };
        }
        SUBCASE("terrain material")
        {
            edit = [terrain]
            {
                events::terrain::SetTerrainMaterialPathCommand material;
                material.terrainEntity = terrain;
                material.materialPath = "rock.vfTerrainMat";
                bus().execute(material);
            };
        }

        edit();
        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        REQUIRE_FALSE(fixture.isSaveDirty(terrain));
        edit();
        CHECK_FALSE(fixture.isSaveDirty(terrain));
    }

    TEST_CASE("terrain_unsaved: a terrain without its collider is unsaved, and saved without one")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        scene::EntityRegistry::getRegistry().emplace<components::TerrainColliderComponent>(entityOf(terrain)).hasCollider =
            true;
        fixture.saveTerrain(terrain);

        events::physics::RemoveTerrainColliderCommand remove;
        remove.terrainEntity = terrain;
        bus().execute(remove);
        CHECK(fixture.isSaveDirty(terrain));
        // The service does it together with the physics, which this test has not.
        scene::EntityRegistry::getRegistry().remove<components::TerrainColliderComponent>(entityOf(terrain));
        fixture.saveTerrain(terrain);

        terrain::TerrainFileHeader header;
        std::vector<terrain::TileIndexEntry> index;
        REQUIRE(terrain::TerrainSerializer::readHeader(fixture.terrainPath(), header, index));
        CHECK_FALSE(header.physicsConfig.hasCollider);
    }

    TEST_CASE("terrain_unsaved: every change of the height layers marks the terrain")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        const auto applyRoad = [](uint64_t id, float height)
        {
            events::splineTerrain::ApplySplineDeformCommand road;
            road.splineSamples = {glm::vec3(8.0f, height, 16.0f), glm::vec3(24.0f, height, 16.0f)};
            road.params.corridorWidth = 3.0f;
            road.params.falloffWidth = 1.0f;
            road.splineId = id;
            return bus().query(road);
        };
        REQUIRE(applyRoad(1, 5.0f));
        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        REQUIRE_FALSE(fixture.isSaveDirty(terrain));

        SUBCASE("one more")
        {
            REQUIRE(applyRoad(2, 9.0f));
        }
        SUBCASE("hidden")
        {
            events::splineTerrain::SetSplineHeightLayerVisibleCommand hide;
            hide.splineId = 1;
            hide.visible = false;
            REQUIRE(bus().query(hide));
        }
        SUBCASE("renamed")
        {
            events::splineTerrain::SetHeightLayerNameCommand rename;
            rename.splineId = 1;
            rename.name = "Main road";
            REQUIRE(bus().query(rename));
        }
        SUBCASE("moved")
        {
            REQUIRE(applyRoad(2, 9.0f));
            fixture.saveTerrain(terrain);
            REQUIRE_FALSE(fixture.isSaveDirty(terrain));
            events::splineTerrain::MoveHeightLayerCommand move;
            move.splineId = 1;
            move.newIndex = 1;
            REQUIRE(bus().query(move));
        }
        SUBCASE("removed")
        {
            events::splineTerrain::RemoveSplineHeightLayerCommand remove;
            remove.splineId = 1;
            bus().execute(remove);
        }

        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
    }

    TEST_CASE("terrain_unsaved: what a script does to the ground is not unsaved work")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);

        events::terrainEdit::DeformTerrainCommand crater;
        crater.worldPosition = {16.0f, 16.0f};
        crater.radius = 5.0f;
        crater.amount = -3.0f;
        REQUIRE(bus().execute(crater) > 0);
        fixture.tick();
        CHECK_FALSE(fixture.isSaveDirty(terrain));
    }

    // --- Weights ---

    TEST_CASE("terrain_unsaved: weights that change after a save are in the next one")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        REQUIRE(weightInFile(fixture, 0, 0, 3) == 0.0f);

        events::splineTerrain::GetSplineOriginalWeightsQuery original;
        original.splineSamples = lineInTileZeroZero();
        original.totalHalfWidth = 4.0f;
        const auto before = bus().query(original);
        REQUIRE(before.size() == 1);

        events::terrain::SaveWeightMapsCommand saveWeights;
        saveWeights.terrainEntity = terrain;
        saveWeights.path = fixture.fileBesideTerrain("unpainted.vfWeights").generic_string();
        REQUIRE(bus().execute(saveWeights));

        // The renderer may have released what the tile holds in memory, now and before every step below.
        const auto release = [&fixture]
        {
            fixture.service.releaseTileRAMData(fixture.tileAt(0, 0));
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasHeightData());
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasWeightMap());
        };

        release();
        REQUIRE(paintSpline(3));
        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);
        CHECK(weightInFile(fixture, 0, 0, 3) == doctest::Approx(0.5f).epsilon(0.02)); // shared with the base layer

        release();
        SUBCASE("undone")
        {
            events::splineTerrain::RestoreSplineWeightsCommand undo;
            undo.originalWeights = before;
            bus().execute(undo);
        }
        SUBCASE("read from a weight file")
        {
            events::terrain::LoadWeightMapsCommand load;
            load.terrainEntity = terrain;
            load.path = saveWeights.path;
            REQUIRE(bus().execute(load));
        }
        CHECK(fixture.isSaveDirty(terrain));
        CHECK(weightInTheMiddle(fixture.tileAt(0, 0).weightMap, 3) == 0.0f);
        CHECK(fixture.tileAt(0, 0).hasHeightData()); // or reading it later would bring the painted weights back
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);
        CHECK(weightInFile(fixture, 0, 0, 3) == 0.0f);
    }

    // --- Seams ---

    TEST_CASE("terrain_unsaved: a hole at the border of a tile is saved in its neighbour too")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        useHoleBrush(terrain, 0.4f);

        SUBCASE("the neighbour is in memory") {}
        SUBCASE("the renderer has released the neighbour")
        {
            fixture.service.releaseTileRAMData(fixture.tileAt(0, 0));
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasHeightData());
        }

        // Only the last quad of a row in the tile (-1, 0). The seam gives it to the first quad of the tile (0, 0).
        events::holeBrush::ApplyHoleBrushCommand dab;
        dab.worldPosition = {-0.5f, 0.0f, 16.5f};
        dab.isFirstApplication = true;
        bus().execute(dab);

        const std::vector<uint8_t> left = fixture.tileAt(-1, 0).holeMask;
        const std::vector<uint8_t> right = fixture.tileAt(0, 0).holeMask;
        REQUIRE(std::ranges::count_if(left, [](uint8_t hole) { return hole != 0; }) == 1);
        REQUIRE(std::ranges::count_if(right, [](uint8_t hole) { return hole != 0; }) == 1);

        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);
        CHECK(holesInFile(fixture, -1, 0) == left);
        CHECK(holesInFile(fixture, 0, 0) == right);
    }

    TEST_CASE("terrain_unsaved: a ramp that ends at the border of a tile leaves no step in the file")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.sculpt(terrain, -1, 0, 0.0f);
        fixture.sculpt(terrain, 0, 0, 0.0f);
        fixture.saveTerrain(terrain);
        useRampBrush(terrain);

        SUBCASE("the neighbour is in memory") {}
        SUBCASE("the renderer has released the neighbour")
        {
            fixture.service.releaseTileRAMData(fixture.tileAt(0, 0));
            REQUIRE_FALSE(fixture.tileAt(0, 0).hasHeightData());
        }

        // From the ground up to 10 m. The second click stops short of the border, so only the seam reaches the tile (0, 0).
        clickBrush({-24.0f, 0.0f, 16.0f});
        clickBrush({-7.5f, 10.0f, 16.0f});

        CHECK(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);

        std::vector<float> left;
        std::vector<float> right;
        REQUIRE(terrain::TerrainSerializer::readTileHeights(fixture.terrainPath(), fixture.entryInFile(-1, 0), left));
        REQUIRE(terrain::TerrainSerializer::readTileHeights(fixture.terrainPath(), fixture.entryInFile(0, 0), right));
        const auto side = static_cast<std::size_t>(std::lround(std::sqrt(static_cast<double>(left.size()))));
        REQUIRE(side * side == left.size());
        REQUIRE(right.size() == left.size());
        CHECK(*std::ranges::max_element(left) > 5.0f);
        for (std::size_t row = 0; row < side; ++row)
        {
            CAPTURE(row);
            CHECK(left[row * side + side - 1] == doctest::Approx(right[row * side]).epsilon(0.01));
        }
    }

    // --- Palettes ---

    TEST_CASE("terrain_unsaved: a palette that was emptied is empty after the next load")
    {
        services::VegetationBrushServiceImpl vegetationBrush;
        TerrainWorldFixture fixture;
        vegetationBrush.registerEventHandlers();
        const services::EntityHandle terrain = fixture.createTerrain();

        vegetation::ScatterProfile onlyBiomes; // has no rules of its own
        onlyBiomes.biomes.resize(1);
        setFoliagePalette(foliagePalette("oak.vfMesh"));
        setScatterProfile(onlyBiomes);
        setBillboardPalette(billboardPalette("grass.vfImage"));
        fixture.saveTerrain(terrain);

        fixture.service.deleteTerrain(terrain);
        setFoliagePalette({});
        setScatterProfile({});
        const services::EntityHandle loaded = fixture.loadTerrain();
        CHECK(fixture.service.getFoliagePalette() == foliagePalette("oak.vfMesh"));
        CHECK(fixture.service.getFoliageScatterProfile() == onlyBiomes);
        CHECK(bus().query(events::vegetation::GetBillboardPaletteQuery{}) == billboardPalette("grass.vfImage"));

        setFoliagePalette({});
        setScatterProfile({});
        setBillboardPalette({});
        CHECK(fixture.isSaveDirty(loaded));
        fixture.saveTerrain(loaded);

        fixture.service.deleteTerrain(loaded);
        fixture.loadTerrain();
        CHECK(fixture.service.getFoliagePalette().empty());
        CHECK(fixture.service.getFoliageScatterProfile() == vegetation::ScatterProfile{});
        CHECK(bus().query(events::vegetation::GetBillboardPaletteQuery{}).empty());
    }

    TEST_CASE("terrain_unsaved: a save does not remove a palette that could not be read")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        setFoliagePalette(foliagePalette("oak.vfMesh"));
        fixture.saveTerrain(terrain);
        fixture.service.deleteTerrain(terrain);
        setFoliagePalette({});

        const std::string damaged = "{ not a palette";
        std::ofstream(foliagePaletteFile(fixture), std::ios::binary | std::ios::trunc) << damaged;
        const services::EntityHandle loaded = fixture.loadTerrain();
        REQUIRE(fixture.service.getFoliagePalette().empty());
        TerrainOps::setVegetation(0, 0, 1);
        fixture.saveTerrain(loaded);
        CHECK(bytesOf(foliagePaletteFile(fixture)) == damaged);

        setFoliagePalette(foliagePalette("birch.vfMesh")); // now somebody made a new one
        fixture.saveTerrain(loaded);
        CHECK(foliagePaletteInFile(fixture) == foliagePalette("birch.vfMesh"));
    }

    TEST_CASE("terrain_unsaved: a palette that replaced an unreadable file can be emptied")
    {
        services::VegetationBrushServiceImpl vegetationBrush;
        TerrainWorldFixture fixture;
        vegetationBrush.registerEventHandlers();
        const services::EntityHandle terrain = fixture.createTerrain();
        vegetation::ScatterProfile profile;
        profile.rules.resize(1);
        const auto setAll = [&profile]
        {
            setFoliagePalette(foliagePalette("oak.vfMesh"));
            setScatterProfile(profile);
            setBillboardPalette(billboardPalette("grass.vfImage"));
        };
        const auto emptyAll = []
        {
            setFoliagePalette({});
            setScatterProfile({});
            setBillboardPalette({});
        };
        setAll();
        fixture.saveTerrain(terrain);
        fixture.service.deleteTerrain(terrain);
        emptyAll();

        const std::array files{foliagePaletteFile(fixture),
                               fixture.fileBesideTerrain("hills_foliage") / "foliage_scatter.json",
                               fixture.fileBesideTerrain("hills_vegetation") / "billboard_palette.vfBillboard"};
        for (const auto& file : files)
        {
            REQUIRE(std::filesystem::exists(file));
            std::ofstream(file, std::ios::binary | std::ios::trunc) << "{ not a palette";
        }
        const services::EntityHandle loaded = fixture.loadTerrain();
        setAll();
        fixture.saveTerrain(loaded);
        emptyAll();
        fixture.saveTerrain(loaded);
        for (const auto& file : files)
            CHECK_FALSE(std::filesystem::exists(file)); // or the next load would bring the palette back
    }

    TEST_CASE("terrain_unsaved: the palettes go with their scene")
    {
        TerrainWorldFixture fixture;
        fixture.saveTerrain(fixture.createTerrain());
        vegetation::ScatterProfile profile;
        profile.rules.resize(1);
        setFoliagePalette(foliagePalette("oak.vfMesh"));
        setScatterProfile(profile);

        bus().publish(events::scene::SceneClearedNotification{});
        CHECK(fixture.service.getFoliagePalette().empty());
        CHECK(fixture.service.getFoliageScatterProfile() == vegetation::ScatterProfile{});
        removeFromScene(fixture, fixture.terrains[0]);
    }

    // --- Incremental saves ---

    TEST_CASE("terrain_unsaved: a save of plants or settings alone leaves the tiles where they are")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        const std::vector<terrain::TileIndexEntry> before = fixture.tilesInFile();
        const auto bytes = std::filesystem::file_size(fixture.terrainPath());

        SUBCASE("plants")
        {
            TerrainOps::plant(0, 0);
        }
        SUBCASE("collider settings")
        {
            // Without a collider there is nothing to write, so this one gets it first.
            scene::EntityRegistry::getRegistry().emplace<components::TerrainColliderComponent>(entityOf(terrain));
            events::terrain::SetTerrainColliderPropertiesCommand properties;
            properties.entity = terrain;
            properties.friction = 0.9f;
            bus().execute(properties);
        }

        REQUIRE(fixture.isSaveDirty(terrain));
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);
        CHECK_FALSE(fixture.isSaveDirty(terrain));
        CHECK(fixture.tilesInFile() == before);
        CHECK(std::filesystem::file_size(fixture.terrainPath()) == bytes);
    }

    TEST_CASE("terrain_unsaved: a changed streaming radius is in the file after the next save")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::setStreaming(terrain);
        fixture.saveTerrain(terrain);

        events::terrain::SetTerrainStreamingConfigCommand config;
        config.terrainEntity = terrain;
        config.loadRadius = 111.0f;
        config.unloadRadius = 222.0f;
        bus().execute(config);
        fixture.saveTerrain(terrain);
        CHECK(fixture.wasIncremental);

        terrain::TerrainFileHeader header;
        std::vector<terrain::TileIndexEntry> index;
        REQUIRE(terrain::TerrainSerializer::readHeader(fixture.terrainPath(), header, index));
        CHECK(header.streamingConfig.enabled);
        CHECK(header.streamingConfig.loadRadius == 111.0f);
        CHECK(header.streamingConfig.unloadRadius == 222.0f);
        CHECK(index.size() == 4);
    }

    // --- Undo and redo on a tile that is not loaded ---

    TEST_CASE("terrain_unsaved: an undo reaches a tile that its sector has unloaded")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);

        std::function<void()> undo;
        std::function<void()> checkFile;
        SUBCASE("heights")
        {
            undo = [&] { fixture.sculpt(terrain, 0, 0, 0.05f); };
            checkFile = [&] { CHECK(lastHeightInFile(fixture, 0, 0) == doctest::Approx(0.05f * 1088.0f).epsilon(0.01)); };
        }
        SUBCASE("weights")
        {
            undo = [&]
            {
                events::terrain::StrokeTileState state;
                state.kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Weights);
                state.weightMap = fixture.tileAt(-1, -1).weightMap;
                REQUIRE(state.weightMap.isInitialized());
                for (uint32_t channel = 0; channel < 8; ++channel)
                    std::ranges::fill(state.weightMap.layerWeights[channel], channel == 2 ? 1.0f : 0.0f);
                restoreStroke(terrain, {state});
            };
            checkFile = [&] { CHECK(weightInFile(fixture, 0, 0, 2) > 0.9f); };
        }
        SUBCASE("holes")
        {
            undo = [&]
            {
                events::terrain::StrokeTileState state;
                state.kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Holes);
                state.holeMask.assign(32u * 32u, 0);
                state.holeMask[100] = 1;
                restoreStroke(terrain, {state});
            };
            checkFile = [&]
            {
                const auto holes = holesInFile(fixture, 0, 0);
                REQUIRE(holes.size() == 32u * 32u);
                CHECK(holes[100] != 0);
            };
        }
        SUBCASE("a cave")
        {
            undo = [&]
            {
                events::caveBrush::CaveTileState state; // no cave, but its hole
                state.holeMask.assign(32u * 32u, 0);
                state.holeMask[100] = 1;
                events::caveBrush::RestoreCaveStateCommand cmd;
                cmd.entityId = terrain.id;
                cmd.tiles = {state};
                bus().execute(cmd);
            };
            checkFile = [&]
            {
                const auto holes = holesInFile(fixture, 0, 0);
                REQUIRE(holes.size() == 32u * 32u);
                CHECK(holes[100] != 0);
            };
        }
        SUBCASE("the paint of a spline")
        {
            undo = [&]
            {
                events::splineTerrain::RestoreSplineWeightsCommand cmd;
                terrain::TileWeightMapData weights = fixture.tileAt(-1, -1).weightMap;
                for (uint32_t channel = 0; channel < 8; ++channel)
                    std::ranges::fill(weights.layerWeights[channel], channel == 4 ? 1.0f : 0.0f);
                cmd.originalWeights[{0, 0}] = weights;
                bus().execute(cmd);
            };
            checkFile = [&] { CHECK(weightInFile(fixture, 0, 0, 4) > 0.9f); };
        }
        SUBCASE("vegetation and foliage")
        {
            undo = []
            {
                TerrainOps::setVegetation(0, 0, 3);
                TerrainOps::setFoliage(0, 0, 3);
            };
            checkFile = [&]
            {
                fixture.activateSector({0, 0});
                fixture.tick();
                TerrainOps::checkPlants(0, 0, 3);
                fixture.unloadTile(0, 0);
            };
        }

        undo();
        CHECK(fixture.hasTile(0, 0));
        CHECK(fixture.isSaveDirty(terrain));
        fixture.tick();
        CHECK(fixture.hasTile(0, 0)); // nothing else holds the change yet
        fixture.saveTerrain(terrain);
        fixture.tick();
        CHECK_FALSE(fixture.hasTile(0, 0)); // its sector is still not loaded
        checkFile();
    }

    TEST_CASE("terrain_unsaved: an undo keeps the plants of a tile that it brings back")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::plant(0, 0);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);

        fixture.sculpt(terrain, 0, 0, 0.05f);
        TerrainOps::checkPlants(0, 0, 1);
        fixture.saveTerrain(terrain);
        for (const std::filesystem::path& file : fixture.plantFiles())
            CHECK(std::filesystem::exists(file));
    }

    TEST_CASE("terrain_unsaved: an undo over two tiles, of which one is gone, not loaded or not readable")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        const std::vector<events::terrain::StrokeTileState> stroke{heightsState(fixture, -1, 0, 0.04f),
                                                                   heightsState(fixture, 0, 0, 0.05f)};

        SUBCASE("not loaded")
        {
            fixture.openWorld();
            fixture.unloadTile(0, 0);
            restoreStroke(terrain, stroke);
            fixture.saveTerrain(terrain);
            CHECK(lastHeightInFile(fixture, -1, 0) == doctest::Approx(0.04f * 1088.0f).epsilon(0.01));
            CHECK(lastHeightInFile(fixture, 0, 0) == doctest::Approx(0.05f * 1088.0f).epsilon(0.01));
        }
        SUBCASE("removed from the terrain")
        {
            REQUIRE(fixture.service.removeTile(terrain, 0, 0));
            restoreStroke(terrain, stroke);
            CHECK_FALSE(fixture.hasTile(0, 0)); // the stroke did not remove it, so its undo does not bring it back
            CHECK(fixture.tileAt(-1, 0).heightData.back() == doctest::Approx(0.04f * 1088.0f));
        }
        SUBCASE("not readable")
        {
            fixture.openWorld();
            fixture.unloadTile(0, 0);
            const std::vector<float> heights = fixture.tileAt(-1, 0).heightData;
            {
                const FileLock locked(fixture.terrainPath());
                CHECK_THROWS(restoreStroke(terrain, stroke)); // so that the undo history keeps the stroke
                CHECK(fixture.tileAt(-1, 0).heightData == heights);
                CHECK_FALSE(fixture.isSaveDirty(terrain));
            }
            restoreStroke(terrain, stroke);
            CHECK(fixture.tileAt(-1, 0).heightData.back() == doctest::Approx(0.04f * 1088.0f));
            CHECK(fixture.tileAt(0, 0).heightData.back() == doctest::Approx(0.05f * 1088.0f));
        }
    }

    // --- Clear All ---

    TEST_CASE("terrain_unsaved: clearing all plants clears the tiles that are not loaded too")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        TerrainOps::plant(0, 0);
        TerrainOps::plant(-1, -1);
        fixture.saveTerrain(terrain);
        fixture.openWorld();
        fixture.unloadTile(0, 0);

        TerrainOps::eraseAllPlants();
        CHECK(fixture.isSaveDirty(terrain));
        TerrainOps::checkPlants(-1, -1, 0);

        SUBCASE("when the tile loads")
        {
            fixture.activateSector({0, 0});
            fixture.tick();
            TerrainOps::checkPlants(0, 0, 0);

            TerrainOps::plant(0, 0); // planted after it, so it stays
            fixture.saveTerrain(terrain);
            fixture.unloadTile(0, 0);
            fixture.activateSector({0, 0});
            fixture.tick();
            TerrainOps::checkPlants(0, 0, 1);
        }
        SUBCASE("in the files")
        {
            fixture.saveTerrain(terrain);
            for (const std::filesystem::path& file : fixture.plantFiles())
                CHECK_FALSE(std::filesystem::exists(file));
            fixture.activateSector({0, 0});
            fixture.tick();
            TerrainOps::checkPlants(0, 0, 0);
        }
        SUBCASE("also in the files of a Save As")
        {
            REQUIRE(fixture.trySaveWhole(terrain, "copy"));
            for (const std::filesystem::path& file : fixture.plantFiles("copy"))
                CHECK_FALSE(std::filesystem::exists(file));
            for (const std::filesystem::path& file : fixture.plantFiles())
                CHECK(std::filesystem::exists(file)); // the old terrain keeps its plants
        }
        SUBCASE("not without a save")
        {
            fixture.service.deleteTerrain(terrain);
            fixture.closeWorld();
            fixture.loadTerrain();
            TerrainOps::checkPlants(0, 0, 1);
            TerrainOps::checkPlants(-1, -1, 1);
        }
    }

    // --- The plant files of a removed tile ---

    TEST_CASE("terrain_unsaved: a save of the whole terrain removes the plant files of tiles that are gone, and no others")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        setFoliagePalette(foliagePalette("oak.vfMesh"));
        TerrainOps::plant(0, 0);
        TerrainOps::plant(-1, 0);
        TerrainOps::plant(-1, -1);
        fixture.saveTerrain(terrain);

        const PlantPaths leftOver = fixture.plantFiles("hills", "tile_7_-3"); // of a tile that the terrain does not have
        const PlantPaths otherName = fixture.plantFiles("hills", "tile_a_b");
        const std::filesystem::path notes = fixture.fileBesideTerrain("hills_foliage") / "tile_7_-3.txt";
        for (const auto& file : {leftOver[0], leftOver[1], otherName[0], otherName[1], notes})
            std::ofstream(file) << "x";

        TerrainOps::plant(-1, -1);
        fixture.saveTerrain(terrain);
        REQUIRE(fixture.wasIncremental);
        CHECK(std::filesystem::exists(leftOver[0])); // an incremental save touches the files of its own tiles only
        CHECK(std::filesystem::exists(leftOver[1]));

        fixture.openWorld();
        fixture.unloadTile(-1, 0);
        REQUIRE(fixture.service.removeTile(terrain, 0, 0));
        REQUIRE(fixture.trySaveWhole(terrain));

        for (const std::size_t kind : {std::size_t{0}, std::size_t{1}})
        {
            CAPTURE(kind);
            CHECK_FALSE(std::filesystem::exists(fixture.plantFiles()[kind]));
            CHECK_FALSE(std::filesystem::exists(leftOver[kind]));
            CHECK(std::filesystem::exists(fixture.plantFiles("hills", "tile_-1_0")[kind])); // unloaded, not removed
            CHECK(std::filesystem::exists(fixture.plantFiles("hills", "tile_-1_-1")[kind]));
            CHECK(std::filesystem::exists(otherName[kind]));
        }
        CHECK(std::filesystem::exists(notes));
        CHECK(foliagePaletteInFile(fixture) == foliagePalette("oak.vfMesh"));
    }

    // --- Loading a terrain in the editor ---

    TEST_CASE("terrain_unsaved: a file that cannot be read does not cost the open terrain")
    {
        TerrainWorldFixture fixture;
        const services::EntityHandle terrain = fixture.createTerrain();
        fixture.saveTerrain(terrain);
        std::filesystem::copy_file(fixture.terrainPath(), fixture.terrainPath("valley"));
        fixture.sculpt(terrain, 0, 0, 0.05f); // unsaved

        services::EntityHandle loaded;
        const auto subscription = bus().subscribe<events::terrain::TerrainLoadedNotification>(
            [&loaded](const events::terrain::TerrainLoadedNotification& notification)
            {
                loaded = notification.terrainEntity;
            });

        events::terrain::BeginTerrainLoadCommand load;
        SUBCASE("damaged or missing")
        {
            SUBCASE("damaged")
            {
                std::ofstream(fixture.terrainPath("valley"), std::ios::binary | std::ios::trunc) << "not a terrain";
                load.path = fixture.terrainPath("valley");
            }
            SUBCASE("missing") { load.path = fixture.terrainPath("nowhere"); }

            const services::TerrainLoadOutcome outcome = bus().execute(load);
            CHECK_FALSE(outcome.loaded);
            CHECK(outcome.error.find(std::filesystem::path(load.path).filename().string()) != std::string::npos);
            CHECK(fixture.tileCount() == 4);
            CHECK(fixture.isSaveDirty(terrain));
            CHECK(fixture.tileAt(0, 0).heightData.back() == doctest::Approx(0.05f * 1088.0f));
            CHECK_FALSE(loaded.isValid());
            CHECK_FALSE(fixture.service.isSaveLocked());
        }
        SUBCASE("readable")
        {
            load.path = fixture.terrainPath("valley");
            const services::TerrainLoadOutcome outcome = bus().execute(load);
            CHECK(outcome.loaded);
            CHECK(outcome.error.empty());
            CHECK(fixture.tileCount() == 4);
            CHECK_FALSE(fixture.service.hasTerrainComponent(terrain));
            fixture.keep(loaded);
            CHECK_FALSE(fixture.isSaveDirty(loaded));
        }
        bus().unsubscribe(subscription);
    }
}
