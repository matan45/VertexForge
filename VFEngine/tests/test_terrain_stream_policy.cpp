#include <doctest.h>
#include <render/gpudriven/terrain/TerrainStreamPolicy.hpp>

// VK-1743 / VK-1744: the pure decisions of TerrainStreamManager.

using namespace render::gpudriven;

namespace
{
    constexpr uint32_t kLodCount = 6; // TERRAIN_LOD_LEVEL_COUNT

    CompletedTerrainTileLoad cleanLoad()
    {
        CompletedTerrainTileLoad load;
        load.loadSucceeded = true;
        load.tileResident = true;
        load.uploadBudgetLeft = true;
        load.submitEditSequence = 4;
        load.lastEditSequence = 0;
        return load;
    }
}

TEST_SUITE("TerrainStreamPolicy")
{
    TEST_CASE("VK-1744: the loaded LOD is found over every LOD, not only 0 to 3")
    {
        CHECK(lowestLoadedTerrainLOD(0b000000, kLodCount) == kNoLoadedTerrainLOD);
        CHECK(lowestLoadedTerrainLOD(0b000001, kLodCount) == 0);
        CHECK(lowestLoadedTerrainLOD(0b001010, kLodCount) == 1);
        CHECK(lowestLoadedTerrainLOD(0b010000, kLodCount) == 4); // only LOD 4 left
        CHECK(lowestLoadedTerrainLOD(0b100000, kLodCount) == 5); // only the fallback left
        CHECK(lowestLoadedTerrainLOD(0b110000, kLodCount) == 4);
        // Bits past the LOD count are not LODs.
        CHECK(lowestLoadedTerrainLOD(0b1000000, kLodCount) == kNoLoadedTerrainLOD);
    }

    TEST_CASE("VK-1744: a full eviction frees one allocation per loaded LOD, all six included")
    {
        CHECK(terrainLODsToEvict(0b111111, kLodCount) == 6);
        CHECK(terrainLODsToEvict(0b110000, kLodCount) == 2); // the old loop freed neither
        CHECK(terrainLODsToEvict(0b000000, kLodCount) == 0);
        CHECK(terrainLODsToEvict(0b101010, kLodCount) == 3);
    }

    TEST_CASE("VK-1743: an owed remesh is the TerrainGrid predicate")
    {
        CHECK(terrainTileOwesRegeneration(true, false, 0x3F));
        CHECK(terrainTileOwesRegeneration(false, true, 0x01)); // edge sync regenerates regardless of isDirty
        CHECK_FALSE(terrainTileOwesRegeneration(true, false, 0)); // heights reloaded, nothing to remesh
        CHECK_FALSE(terrainTileOwesRegeneration(false, false, 0x3F));
    }

    TEST_CASE("VK-1743: a load for an unedited tile is applied")
    {
        CHECK(decideCompletedTerrainTileLoad(cleanLoad()) == CompletedTerrainTileLoadAction::Apply);

        // A stamp older than the submit: that edit was uploaded before the load was asked for.
        CompletedTerrainTileLoad olderEdit = cleanLoad();
        olderEdit.lastEditSequence = 3;
        CHECK(decideCompletedTerrainTileLoad(olderEdit) == CompletedTerrainTileLoadAction::Apply);
    }

    TEST_CASE("VK-1743: an edit made between the submit and the completion survives")
    {
        SUBCASE("edited and already uploaded: only the sequence tells")
        {
            CompletedTerrainTileLoad load = cleanLoad();
            load.lastEditSequence = 5;
            CHECK(decideCompletedTerrainTileLoad(load) == CompletedTerrainTileLoadAction::DropEditedSinceSubmit);
        }
        SUBCASE("edited and remeshed, not uploaded yet")
        {
            CompletedTerrainTileLoad load = cleanLoad();
            load.tileHasGPUDirtyLOD = true;
            CHECK(decideCompletedTerrainTileLoad(load) == CompletedTerrainTileLoadAction::DropEditedSinceSubmit);
        }
        SUBCASE("edited, not remeshed yet (a hole painted this frame)")
        {
            CompletedTerrainTileLoad load = cleanLoad();
            load.tileOwesRegeneration = true;
            CHECK(decideCompletedTerrainTileLoad(load) == CompletedTerrainTileLoadAction::DropEditedSinceSubmit);
        }
    }

    TEST_CASE("a load is dropped when the tile got its LODs in another way")
    {
        CompletedTerrainTileLoad load = cleanLoad();
        load.tileHasEveryLOD = true; // a terrain save read them, and its thread reads them now
        CHECK(decideCompletedTerrainTileLoad(load) == CompletedTerrainTileLoadAction::DropNotNeeded);
    }

    TEST_CASE("streaming rests only after a pass that did nothing and left nothing open")
    {
        CHECK(isTerrainStreamingSettled({}));
        CHECK_FALSE(isTerrainStreamingSettled({.uploaded = true}));
        CHECK_FALSE(isTerrainStreamingSettled({.loadsInFlight = true}));
        CHECK_FALSE(isTerrainStreamingSettled({.evicted = true}));
        // A tile that a terrain save made wait would stay coarse until the camera moves.
        CHECK_FALSE(isTerrainStreamingSettled({.loadPutOff = true}));
        // VK-1985: so would one whose LOD the GPU had no memory for.
        CHECK_FALSE(isTerrainStreamingSettled({.uploadPutOff = true}));
    }

    TEST_CASE("VK-1743: failed, non-resident and over-budget loads are dropped as before")
    {
        CompletedTerrainTileLoad failed = cleanLoad();
        failed.loadSucceeded = false;
        CHECK(decideCompletedTerrainTileLoad(failed) == CompletedTerrainTileLoadAction::DropFailed);

        CompletedTerrainTileLoad gone = cleanLoad();
        gone.tileResident = false;
        CHECK(decideCompletedTerrainTileLoad(gone) == CompletedTerrainTileLoadAction::DropNotResident);

        CompletedTerrainTileLoad busy = cleanLoad();
        busy.uploadBudgetLeft = false;
        CHECK(decideCompletedTerrainTileLoad(busy) == CompletedTerrainTileLoadAction::DropOverBudget);

        // An edit outranks the budget: the reason reported is the edit.
        busy.tileOwesRegeneration = true;
        CHECK(decideCompletedTerrainTileLoad(busy) == CompletedTerrainTileLoadAction::DropEditedSinceSubmit);
    }
}
