#pragma once

#include <cstdint>

// Pure decisions of TerrainStreamManager. Header-only and free of Vulkan/GLM so the Tests project
// can pin them (test_terrain_stream_policy.cpp).
namespace render::gpudriven
{
    // TerrainTileStreamInfo::currentLoadedLOD when no LOD of the tile is loaded.
    inline constexpr uint8_t kNoLoadedTerrainLOD = 255;

    // VK-1744: the finest loaded LOD of a loadedLODMask, over ALL lodCount LODs. The old loop
    // stopped at LOD 3, so a tile holding only LOD 4 or 5 kept a stale currentLoadedLOD.
    [[nodiscard]] constexpr uint8_t lowestLoadedTerrainLOD(uint32_t loadedLODMask, uint32_t lodCount) noexcept
    {
        for (uint32_t lod = 0; lod < lodCount && lod < 32; ++lod)
        {
            if ((loadedLODMask & (1u << lod)) != 0)
                return static_cast<uint8_t>(lod);
        }
        return kNoLoadedTerrainLOD;
    }

    // VK-1744: how many LODs a full tile eviction frees (one free per loaded LOD, over ALL LODs).
    [[nodiscard]] constexpr uint32_t terrainLODsToEvict(uint32_t loadedLODMask, uint32_t lodCount) noexcept
    {
        uint32_t count = 0;
        for (uint32_t lod = 0; lod < lodCount && lod < 32; ++lod)
        {
            if ((loadedLODMask & (1u << lod)) != 0)
                ++count;
        }
        return count;
    }

    // VK-1743: the tile owes a CPU mesh rebuild, i.e. an edit (sculpt, hole, paint, runtime edit)
    // changed its heights or hole mask and TerrainGrid::regenerateDirtyTiles has not remeshed every
    // dirty LOD yet. Same predicate as that function: edge-sync tiles regenerate whatever isDirty says.
    [[nodiscard]] constexpr bool terrainTileOwesRegeneration(bool isDirty, bool edgeSyncDirty, uint32_t dirtyLODMask) noexcept
    {
        return (isDirty || edgeSyncDirty) && dirtyLODMask != 0;
    }

    // What one streaming pass did or left open.
    struct TerrainStreamPass
    {
        bool uploaded = false;
        bool loadsInFlight = false;
        bool evicted = false;    // the freed budget may allow uploads in the next pass
        bool loadPutOff = false; // a tile could not be loaded yet, for example during a terrain save
        bool uploadPutOff = false; // the GPU had no room for a LOD, and memory can come back at any time
    };

    // After such a pass nothing changes until the camera moves or a tile does, so the next passes are skipped.
    [[nodiscard]] constexpr bool isTerrainStreamingSettled(const TerrainStreamPass& pass) noexcept
    {
        return !pass.uploaded && !pass.loadsInFlight && !pass.evicted && !pass.loadPutOff && !pass.uploadPutOff;
    }

    // What pollCompletions knows when an async LOD load (from the .vfTerrain on disk) finishes.
    struct CompletedTerrainTileLoad
    {
        bool loadSucceeded = false;
        bool tileResident = false;          // the tile is in this frame's visible set
        bool tileHasGPUDirtyLOD = false;    // an edit was remeshed but not uploaded yet
        bool tileOwesRegeneration = false;  // an edit is not remeshed yet (terrainTileOwesRegeneration)
        bool tileHasEveryLOD = false;       // read or built in the meantime, for example by a terrain save
        bool uploadBudgetLeft = true;
        // Edit sequence numbers of TerrainStreamManager: the value when the load was submitted, and
        // the value recorded the last time an edit of this tile was uploaded (0 = none recorded).
        uint64_t submitEditSequence = 0;
        uint64_t lastEditSequence = 0;
    };

    enum class CompletedTerrainTileLoadAction : uint8_t
    {
        Apply,
        DropFailed,
        DropNotResident,
        DropEditedSinceSubmit, // applying it would overwrite the edit with what the file held before
        DropNotNeeded,         // applying it would replace meshes that the thread of a save may be reading
        DropOverBudget         // re-queued by the normal streaming pass
    };

    // VK-1743: a load carries the file's LODs and hole mask as they were when it was submitted. Any
    // edit of the tile after that, at whatever stage it is (not remeshed, remeshed but not uploaded,
    // already uploaded), makes the load stale.
    [[nodiscard]] constexpr CompletedTerrainTileLoadAction decideCompletedTerrainTileLoad(const CompletedTerrainTileLoad& load) noexcept
    {
        if (!load.loadSucceeded)
            return CompletedTerrainTileLoadAction::DropFailed;
        if (!load.tileResident)
            return CompletedTerrainTileLoadAction::DropNotResident;
        if (load.tileHasGPUDirtyLOD || load.tileOwesRegeneration || load.lastEditSequence > load.submitEditSequence)
            return CompletedTerrainTileLoadAction::DropEditedSinceSubmit;
        if (load.tileHasEveryLOD)
            return CompletedTerrainTileLoadAction::DropNotNeeded;
        if (!load.uploadBudgetLeft)
            return CompletedTerrainTileLoadAction::DropOverBudget;
        return CompletedTerrainTileLoadAction::Apply;
    }
}
