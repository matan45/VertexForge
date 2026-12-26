#include <doctest.h>
#include <render/gpudriven/terrain/TerrainHoleLodPolicy.hpp>

// VK-1740: the lodNMeshletData slot the terrain tile GPU record carries, built only from the GPU
// allocation. The shadow task shader reads .w as "this LOD is available" and as its meshlet count.

using render::gpudriven::TerrainLodAllocationView;
using render::gpudriven::TerrainLodMeshletSlot;
using render::gpudriven::resolveTerrainLodMeshletSlot;

TEST_SUITE("TerrainHoleLodPolicy")
{
    TEST_CASE("an unallocated LOD is an all-zero slot whatever was recorded for it")
    {
        // An evicted LOD: the allocation was reset, so the CPU tile's count can no longer leak in.
        TerrainLodAllocationView evicted;
        evicted.isAllocated = false;
        CHECK(resolveTerrainLodMeshletSlot(evicted) == TerrainLodMeshletSlot{});

        // Even stale numbers in an unallocated view give a zero slot.
        TerrainLodAllocationView stale{false, 128, 40, 9000, 32};
        CHECK(resolveTerrainLodMeshletSlot(stale) == TerrainLodMeshletSlot{});
    }

    TEST_CASE("an allocated LOD carries its offsets and its recorded surface count")
    {
        const TerrainLodAllocationView alloc{true, 128, 40, 9000, 32};
        const TerrainLodMeshletSlot slot = resolveTerrainLodMeshletSlot(alloc);
        CHECK(slot.meshletOffset == 128);
        CHECK(slot.meshletCount == 40);
        CHECK(slot.baseVertexOffset == 9000);
        CHECK(slot.surfaceMeshletCount == 32);
    }

    TEST_CASE(".w is 0 exactly when no meshlet is allocated, and never above the allocated count")
    {
        // Allocated without meshlets.
        CHECK(resolveTerrainLodMeshletSlot({true, 0, 0, 500, 7}).surfaceMeshletCount == 0);

        // Unknown surface count (a meshlet cache read from disk): every allocated meshlet.
        CHECK(resolveTerrainLodMeshletSlot({true, 10, 12, 0, 0}).surfaceMeshletCount == 12);

        // A recorded count above the allocation is clamped to it.
        CHECK(resolveTerrainLodMeshletSlot({true, 10, 12, 0, 99}).surfaceMeshletCount == 12);

        for (uint32_t count = 0; count < 8; ++count)
        {
            for (uint32_t surface = 0; surface < 12; ++surface)
            {
                CAPTURE(count);
                CAPTURE(surface);
                const TerrainLodMeshletSlot slot = resolveTerrainLodMeshletSlot({true, 3, count, 0, surface});
                CHECK((slot.surfaceMeshletCount == 0) == (count == 0));
                CHECK(slot.surfaceMeshletCount <= count);
            }
        }
    }
}
