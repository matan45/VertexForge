#include <doctest.h>

#include "terrain/BrushFalloff.hpp"
#include "vegetation/VegetationSpatialGrid.hpp"
#include "vegetation/VegetationSerializer.hpp"
#include "data/VegetationUndoCommands.hpp"
#include "events/EventDispatcher.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/vegetation/GrassEvents.hpp"
#include "events/vegetation/VegetationBrushEvents.hpp"
#include "impl/vegetation/VegetationBrushServiceImpl.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <random>
#include <utility>
#include <vector>

// ============================================================
// Grass brush expansion unit tests (falloff, masks, serialization, undo)
// ============================================================

TEST_SUITE("GrassBrush") {

// ---- Shared brush falloff curve ----

TEST_CASE("applyFalloff: Constant is full influence everywhere") {
    CHECK(terrain::applyFalloff(0.0f, terrain::BrushFalloff::Constant) == doctest::Approx(1.0f));
    CHECK(terrain::applyFalloff(1.0f, terrain::BrushFalloff::Constant) == doctest::Approx(1.0f));
}

TEST_CASE("applyFalloff: Linear ramps 1 -> 0") {
    CHECK(terrain::applyFalloff(0.0f, terrain::BrushFalloff::Linear) == doctest::Approx(1.0f));
    CHECK(terrain::applyFalloff(0.5f, terrain::BrushFalloff::Linear) == doctest::Approx(0.5f));
    CHECK(terrain::applyFalloff(1.0f, terrain::BrushFalloff::Linear) == doctest::Approx(0.0f));
}

TEST_CASE("applyFalloff: all curves are full at center and zero at edge") {
    for (auto f : {terrain::BrushFalloff::Linear, terrain::BrushFalloff::Smooth,
                   terrain::BrushFalloff::Sharp})
    {
        CHECK(terrain::applyFalloff(0.0f, f) == doctest::Approx(1.0f));
        CHECK(terrain::applyFalloff(1.0f, f) == doctest::Approx(0.0f));
    }
}

TEST_CASE("applyFalloff: thinning is monotonically decreasing for Smooth") {
    float prev = terrain::applyFalloff(0.0f, terrain::BrushFalloff::Smooth);
    for (float t = 0.1f; t <= 1.0f; t += 0.1f)
    {
        float v = terrain::applyFalloff(t, terrain::BrushFalloff::Smooth);
        CHECK(v <= prev + 1e-5f);
        prev = v;
    }
}

// ---- Layer-aware spatial grid (C4) ----

TEST_CASE("VegetationSpatialGrid: hasNeighborOfOtherLayer ignores same layer") {
    vegetation::VegetationSpatialGrid grid;
    grid.setCellSize(2.0f);
    grid.insert(0, glm::vec3(10.0f, 0.0f, 10.0f), /*layer*/ 1);

    // Same layer (1) -> not considered "other"
    CHECK_FALSE(grid.hasNeighborOfOtherLayer(glm::vec3(10.2f, 0.0f, 10.0f), 1.0f, 1));
    // Different layer (0) -> the layer-1 instance counts as "other"
    CHECK(grid.hasNeighborOfOtherLayer(glm::vec3(10.2f, 0.0f, 10.0f), 1.0f, 0));
}

TEST_CASE("VegetationSpatialGrid: countWithin counts only inside radius") {
    vegetation::VegetationSpatialGrid grid;
    grid.setCellSize(2.0f);
    grid.insert(0, glm::vec3(0.0f, 0.0f, 0.0f));
    grid.insert(1, glm::vec3(0.5f, 0.0f, 0.0f));
    grid.insert(2, glm::vec3(20.0f, 0.0f, 0.0f));

    CHECK(grid.countWithin(glm::vec3(0.0f), 1.0f) == 2);
    CHECK(grid.countWithin(glm::vec3(0.0f), 100.0f) == 3);
}

TEST_CASE("VegetationSpatialGrid: rebuild preserves per-instance layer") {
    vegetation::VegetationSpatialGrid grid;
    grid.setCellSize(2.0f);

    std::vector<vegetation::BillboardInstance> instances(2);
    instances[0].position = glm::vec3(1.0f, 0.0f, 1.0f);
    instances[0].paletteEntryIndex = 3;
    instances[1].position = glm::vec3(1.2f, 0.0f, 1.0f);
    instances[1].paletteEntryIndex = 3;
    grid.rebuild(instances);

    // A query from a different layer must see these as "other layer"
    CHECK(grid.hasNeighborOfOtherLayer(glm::vec3(1.1f, 0.0f, 1.0f), 1.0f, 0));
    CHECK_FALSE(grid.hasNeighborOfOtherLayer(glm::vec3(1.1f, 0.0f, 1.0f), 1.0f, 3));
}

namespace
{
    // What the grid must answer, from a plain loop over all plants.
    std::vector<uint32_t> plantsWithin(const std::vector<vegetation::BillboardInstance>& plants, const glm::vec3& center,
                                       float radius)
    {
        std::vector<uint32_t> found;
        for (uint32_t i = 0; i < static_cast<uint32_t>(plants.size()); ++i)
        {
            const float dx = plants[i].position.x - center.x;
            const float dz = plants[i].position.z - center.z;
            if (dx * dx + dz * dz <= radius * radius)
                found.push_back(i);
        }
        return found;
    }

    void checkAgainstPlainLoop(const vegetation::VegetationSpatialGrid& grid,
                               const std::vector<vegetation::BillboardInstance>& plants)
    {
        // Below, at and above the cell size of 0.5; the box of the last one has more cells than there are plants.
        for (const float radius : {0.2f, 0.5f, 3.0f, 100.0f})
        {
            for (const glm::vec3 center : {glm::vec3(0.0f), glm::vec3(-31.7f, 5.0f, 12.3f), glm::vec3(63.9f, 0.0f, -63.9f),
                                           glm::vec3(300.0f, 0.0f, 0.0f)})
            {
                CAPTURE(radius);
                CAPTURE(center.x);
                const std::vector<uint32_t> expected = plantsWithin(plants, center, radius);

                std::vector<uint32_t> found;
                for (const vegetation::VegSpatialEntry& entry : grid.queryRadius(center, radius))
                    found.push_back(entry.instanceIndex);
                std::ranges::sort(found);
                CHECK(found == expected); // so none is found twice either
                CHECK(grid.countWithin(center, radius) == expected.size());
                CHECK(grid.hasNeighborWithin(center, radius) == !expected.empty());
                CHECK(grid.hasNeighborOfOtherLayer(center, radius, 1) ==
                      std::ranges::any_of(expected, [&](uint32_t i) { return plants[i].paletteEntryIndex != 1; }));
            }
        }
    }
}

TEST_CASE("VegetationSpatialGrid: it answers like a plain loop over all plants") {
    std::mt19937 random(1977);
    std::uniform_real_distribution<float> coordinate(-64.0f, 64.0f);
    std::vector<vegetation::BillboardInstance> plants(20000);
    for (size_t i = 0; i < plants.size(); ++i)
    {
        plants[i].position = {coordinate(random), coordinate(random), coordinate(random)};
        plants[i].paletteEntryIndex = i % 40 == 0 ? 2 : 1;
    }

    vegetation::VegetationSpatialGrid grid;
    grid.setCellSize(0.5f);
    grid.rebuild(plants);
    checkAgainstPlainLoop(grid, plants);

    SUBCASE("more plants than it was told of")
    {
        grid.clear();
        grid.reserve(100);
        for (uint32_t i = 0; i < static_cast<uint32_t>(plants.size()); ++i)
            grid.insert(i, plants[i].position, plants[i].paletteEntryIndex);
        checkAgainstPlainLoop(grid, plants);
    }
    SUBCASE("cleared, and filled with fewer")
    {
        grid.clear();
        CHECK(grid.countWithin(glm::vec3(0.0f), 1000.0f) == 0);
        plants.resize(500);
        grid.rebuild(plants);
        checkAgainstPlainLoop(grid, plants);
    }
    SUBCASE("another cell size while it is full")
    {
        grid.setCellSize(2.0f);
        checkAgainstPlainLoop(grid, plants);
    }
}

// ---- Serialization round-trip for new per-instance fields (B2/B3/C3) ----

TEST_CASE("VegetationSerializer: instance round-trip preserves height/tint/normal") {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "vf_test_instances.vfvi";

    std::vector<vegetation::BillboardInstance> out(1);
    out[0].position = glm::vec3(3.0f, 4.0f, 5.0f);
    out[0].rotation = 1.2f;
    out[0].scale = 0.75f;
    out[0].paletteEntryIndex = 2;
    out[0].heightScale = 1.4f;
    out[0].tint = 0.8f;
    out[0].normal = glm::normalize(glm::vec3(0.1f, 0.95f, 0.2f));

    REQUIRE(vegetation::VegetationSerializer::saveBillboardInstances(tmp.string(), out));

    std::vector<vegetation::BillboardInstance> in;
    REQUIRE(vegetation::VegetationSerializer::loadBillboardInstances(tmp.string(), in));
    REQUIRE(in.size() == 1);
    CHECK(in[0].scale == doctest::Approx(0.75f));
    CHECK(in[0].paletteEntryIndex == 2);
    CHECK(in[0].heightScale == doctest::Approx(1.4f));
    CHECK(in[0].tint == doctest::Approx(0.8f));
    CHECK(in[0].normal.y == doctest::Approx(out[0].normal.y));

    fs::remove(tmp);
}

TEST_CASE("VegetationSerializer: palette round-trip preserves heightRange/tintJitter") {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "vf_test_palette.json";

    std::vector<vegetation::BillboardPaletteEntry> out(1);
    out[0].texturePath = "grass.vfImage";
    out[0].heightRange = glm::vec2(0.7f, 1.6f);
    out[0].tintJitter = 0.35f;

    REQUIRE(vegetation::VegetationSerializer::saveBillboardPalette(tmp.string(), out));

    std::vector<vegetation::BillboardPaletteEntry> in;
    REQUIRE(vegetation::VegetationSerializer::loadBillboardPalette(tmp.string(), in));
    REQUIRE(in.size() == 1);
    CHECK(in[0].heightRange.x == doctest::Approx(0.7f));
    CHECK(in[0].heightRange.y == doctest::Approx(1.6f));
    CHECK(in[0].tintJitter == doctest::Approx(0.35f));

    fs::remove(tmp);
}

// ---- Stroke undo command (A7) ----

TEST_CASE("VegetationTileSnapshotUndoCommand: execute/undo drive tile state") {
    auto& dispatcher = events::EventDispatcher::instance();
    dispatcher.clear();

    std::map<std::pair<int, int>, std::vector<vegetation::BillboardInstance>> store;
    dispatcher.registerCommandHandler<events::vegetation::SetTileBillboardInstancesCommand>(
        [&store](const events::vegetation::SetTileBillboardInstancesCommand& cmd)
        {
            store[{cmd.tileX, cmd.tileZ}] = cmd.instances;
        });

    std::vector<vegetation::BillboardInstance> before; // empty before the stroke
    std::vector<vegetation::BillboardInstance> after(3); // stroke painted 3

    services::VegetationTileSnapshotUndoCommand cmd("Vegetation Brush");
    cmd.addTile(0, 0, before, after);
    CHECK(cmd.hasChanges());

    cmd.execute(); // redo / apply painted state
    CHECK(store[{0, 0}].size() == 3);

    cmd.undo(); // restore pre-stroke state
    CHECK(store[{0, 0}].size() == 0);

    dispatcher.clear();
}

// code-review #1: hasChanges() must detect same-count content edits (BillboardInstance has no
// no-padding guarantee, so the fix compares field-wise rather than via memcmp).
TEST_CASE("VegetationTileSnapshotUndoCommand: hasChanges detects same-count content edits") {
    std::vector<vegetation::BillboardInstance> before(4);
    for (uint32_t i = 0; i < 4; ++i)
        before[i].position = glm::vec3(static_cast<float>(i), 0.0f, 0.0f);

    SUBCASE("identical content -> no change") {
        std::vector<vegetation::BillboardInstance> after = before;
        services::VegetationTileSnapshotUndoCommand cmd("Vegetation Brush");
        cmd.addTile(0, 0, before, after);
        CHECK_FALSE(cmd.hasChanges());
    }
    SUBCASE("same count, moved instance -> change") {
        std::vector<vegetation::BillboardInstance> after = before;
        after[1].position.z += 3.0f;
        services::VegetationTileSnapshotUndoCommand cmd("Vegetation Brush");
        cmd.addTile(0, 0, before, after);
        CHECK(cmd.hasChanges());
    }
    SUBCASE("same count, changed source -> change") {
        std::vector<vegetation::BillboardInstance> after = before;
        after[0].source = vegetation::InstanceSource::Procedural;
        services::VegetationTileSnapshotUndoCommand cmd("Vegetation Brush");
        cmd.addTile(0, 0, before, after);
        CHECK(cmd.hasChanges());
    }
}

// ---- Tiles that TerrainService does not let anybody edit ----

TEST_CASE("VegetationBrushServiceImpl changes nothing while a save runs, or on a tile whose plants cannot be read") {
    auto& dispatcher = events::EventDispatcher::instance();
    dispatcher.clear();
    bool saveRunning = false;
    bool plantsReadable = true;
    uint32_t added = 0;
    uint32_t removed = 0;
    uint32_t reported = 0;

    services::VegetationBrushServiceImpl service;
    service.registerEventHandlers();
    dispatcher.registerQueryHandler<events::vegetation::GetBillboardPaletteQuery>(
        [](const events::vegetation::GetBillboardPaletteQuery&)
        {
            std::vector<vegetation::BillboardPaletteEntry> palette(1);
            palette[0].texturePath = "grass.vfImage";
            palette[0].paintEnabled = true;
            return palette;
        });
    dispatcher.registerQueryHandler<events::terrain::GetTerrainHeightAtQuery>(
        [](const events::terrain::GetTerrainHeightAtQuery&)
        {
            terrain::TerrainHeightAtResult flat;
            flat.valid = true;
            return flat;
        });
    dispatcher.registerQueryHandler<events::vegetation::GetTileBillboardInstancesQuery>(
        [](const events::vegetation::GetTileBillboardInstancesQuery&)
        {
            return std::vector<vegetation::BillboardInstance>(1); // one at the origin
        });
    dispatcher.registerQueryHandler<events::terrainAuthoring::IsTerrainSaveLockedQuery>(
        [&](const events::terrainAuthoring::IsTerrainSaveLockedQuery&) { return saveRunning; });
    dispatcher.registerQueryHandler<events::vegetation::CanEditTileBillboardInstancesQuery>(
        [&](const events::vegetation::CanEditTileBillboardInstancesQuery&) { return plantsReadable; });
    dispatcher.registerCommandHandler<events::vegetation::AddBillboardInstancesToTileCommand>(
        [&](const events::vegetation::AddBillboardInstancesToTileCommand& cmd)
        {
            added += static_cast<uint32_t>(cmd.instances.size());
        });
    dispatcher.registerCommandHandler<events::vegetation::RemoveBillboardInstancesFromTileCommand>(
        [&](const events::vegetation::RemoveBillboardInstancesFromTileCommand& cmd)
        {
            removed += static_cast<uint32_t>(cmd.indicesToRemove.size());
        });
    dispatcher.subscribe<events::vegetationBrush::VegetationBrushAppliedNotification>(
        [&](const events::vegetationBrush::VegetationBrushAppliedNotification& applied)
        {
            reported += applied.placedCount + applied.erasedCount;
        });

    events::vegetationBrush::VegetationBrushModeChangedNotification active;
    active.isActive = true;
    dispatcher.publish(active);
    events::vegetationBrush::SetVegetationBrushParamsCommand params;
    params.params.radius = 10.0f;
    params.params.spacing = 1.0f;
    SUBCASE("spray") {}
    SUBCASE("single") { params.params.placementMode = vegetation::VegetationPlacementMode::Single; }
    SUBCASE("erase")
    {
        events::vegetationBrush::SetVegetationBrushTypeCommand erase;
        erase.type = vegetation::VegetationBrushType::Erase;
        dispatcher.execute(erase);
    }
    dispatcher.execute(params);

    events::vegetationBrush::ApplyVegetationBrushCommand dab;
    dab.isFirstApplication = true;
    saveRunning = true;
    dispatcher.execute(dab);
    CHECK(added + removed == 0);
    saveRunning = false;
    plantsReadable = false;
    dispatcher.execute(dab);
    CHECK(added + removed == 0);
    CHECK(reported == 0);
    plantsReadable = true;
    dispatcher.execute(dab);
    CHECK(added + removed > 0);
    CHECK(reported == added + removed);

    dispatcher.clear();
}

TEST_CASE("VegetationBrushServiceImpl erases what lies inside the circle, and paints where an undo left room") {
    auto& dispatcher = events::EventDispatcher::instance();
    dispatcher.clear();
    std::vector<vegetation::BillboardInstance> tile; // every tile of the terrain is this one

    services::VegetationBrushServiceImpl service;
    service.registerEventHandlers();
    dispatcher.registerQueryHandler<events::vegetation::GetBillboardPaletteQuery>(
        [](const events::vegetation::GetBillboardPaletteQuery&)
        {
            std::vector<vegetation::BillboardPaletteEntry> palette(1);
            palette[0].texturePath = "grass.vfImage";
            palette[0].paintEnabled = true;
            return palette;
        });
    dispatcher.registerQueryHandler<events::terrain::GetTerrainHeightAtQuery>(
        [](const events::terrain::GetTerrainHeightAtQuery&)
        {
            terrain::TerrainHeightAtResult flat;
            flat.valid = true;
            return flat;
        });
    dispatcher.registerQueryHandler<events::terrainAuthoring::IsTerrainSaveLockedQuery>(
        [](const events::terrainAuthoring::IsTerrainSaveLockedQuery&) { return false; });
    dispatcher.registerQueryHandler<events::vegetation::CanEditTileBillboardInstancesQuery>(
        [](const events::vegetation::CanEditTileBillboardInstancesQuery&) { return true; });
    dispatcher.registerQueryHandler<events::vegetation::GetTileBillboardInstancesQuery>(
        [&](const events::vegetation::GetTileBillboardInstancesQuery&) { return tile; });
    dispatcher.registerCommandHandler<events::vegetation::AddBillboardInstancesToTileCommand>(
        [&](const events::vegetation::AddBillboardInstancesToTileCommand& cmd)
        {
            tile.insert(tile.end(), cmd.instances.begin(), cmd.instances.end());
        });
    dispatcher.registerCommandHandler<events::vegetation::RemoveBillboardInstancesFromTileCommand>(
        [&](const events::vegetation::RemoveBillboardInstancesFromTileCommand& cmd)
        {
            for (const uint32_t index : cmd.indicesToRemove) // sorted descending
            {
                REQUIRE(index < tile.size());
                tile[index] = tile.back();
                tile.pop_back();
            }
        });

    events::vegetationBrush::VegetationBrushModeChangedNotification active;
    active.isActive = true;
    dispatcher.publish(active);
    events::vegetationBrush::SetVegetationBrushParamsCommand params;
    params.params.radius = 4.0f;
    params.params.spacing = 1.0f;
    params.params.positionJitter = 0.0f;
    params.params.density = 4.0f;
    params.params.falloff = terrain::BrushFalloff::Constant;
    dispatcher.execute(params);

    // Both circles lie in the tile between 0 and the tile size, so that one tile takes every plant.
    const glm::vec3 first(8.0f, 0.0f, 8.0f);
    const glm::vec3 second(20.0f, 0.0f, 8.0f);
    const auto countAround = [&](const glm::vec3& center)
    {
        return std::count_if(tile.begin(), tile.end(), [&](const vegetation::BillboardInstance& plant)
        {
            return glm::distance(plant.position, center) <= 4.0f;
        });
    };
    events::vegetationBrush::ApplyVegetationBrushCommand dab;
    dab.isFirstApplication = true;
    dab.worldPosition = first;
    dispatcher.execute(dab);
    dab.isFirstApplication = false;
    dab.worldPosition = second;
    dispatcher.execute(dab);
    const auto aroundFirst = countAround(first);
    REQUIRE(aroundFirst > 0);
    REQUIRE(countAround(second) > 0);

    SUBCASE("a new stroke erases")
    {
        events::vegetationBrush::SetVegetationBrushTypeCommand erase;
        erase.type = vegetation::VegetationBrushType::Erase;
        dispatcher.execute(erase);
        dab.isFirstApplication = true;
        dispatcher.execute(dab);
        CHECK(countAround(second) == 0);
        CHECK(countAround(first) == aroundFirst);
    }
    SUBCASE("the brush changes to erase in the middle of a stroke")
    {
        events::vegetationBrush::SetVegetationBrushTypeCommand erase;
        erase.type = vegetation::VegetationBrushType::Erase;
        dispatcher.execute(erase);
        dispatcher.execute(dab);
        CHECK(countAround(second) == 0);
        CHECK(countAround(first) == aroundFirst);
    }
    SUBCASE("the plants are gone when the next stroke begins")
    {
        tile.clear();
        params.params.spacing = 10.0f; // a single plant would fill the whole circle
        dispatcher.execute(params);
        dab.isFirstApplication = true;
        dispatcher.execute(dab);
        CHECK(countAround(second) > 0);
    }
    SUBCASE("the next stroke keeps its spacing to the plants of the last one")
    {
        params.params.spacing = 10.0f; // every plant fills the whole circle
        dispatcher.execute(params);
        const auto before = tile.size();
        dab.isFirstApplication = true;
        dispatcher.execute(dab);
        CHECK(tile.size() == before);
    }

    dispatcher.clear();
}

} // TEST_SUITE
