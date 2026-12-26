#pragma once

#include <cstdint>

// Pure rules for what the terrain tile GPU record says about each LOD. Header-only and free of
// Vulkan/GLM so the Tests project can pin them (test_terrain_hole_lod_policy.cpp).
namespace render::gpudriven
{
    // One lodNMeshletData vector of TerrainTileGPUData:
    // x = meshlet offset, y = meshlet count (surface + skirts), z = base vertex offset,
    // w = surface-only meshlet count (the shadow task shader's "LOD available" test and count).
    struct TerrainLodMeshletSlot
    {
        uint32_t meshletOffset = 0;
        uint32_t meshletCount = 0;
        uint32_t baseVertexOffset = 0;
        uint32_t surfaceMeshletCount = 0;

        friend constexpr bool operator==(const TerrainLodMeshletSlot&, const TerrainLodMeshletSlot&) = default;
    };

    // The fields of one GPU LOD allocation (TerrainLODAllocation) that the slot is built from.
    struct TerrainLodAllocationView
    {
        bool isAllocated = false;
        uint32_t meshletOffset = 0;
        uint32_t meshletCount = 0;
        uint32_t vertexOffset = 0;
        // Recorded when the LOD was uploaded (TileLODData::mainMeshletCount). 0 = unknown: LODs read
        // from a .vfTerrain meshlet cache do not carry it.
        uint32_t surfaceMeshletCount = 0;
    };

    // VK-1740: every field comes from the GPU allocation, never from the CPU tile. The CPU tile keeps
    // its LOD data after that LOD's allocation is freed (eviction, re-upload), so a CPU count paired
    // with a reset allocation made the shadow pass treat an evicted LOD as available at offset 0.
    //   - not allocated            -> all zero
    //   - allocated, no meshlets   -> w = 0
    //   - allocated, meshlets      -> w = the recorded surface count, at most the allocated count;
    //                                 an unknown (0) surface count falls back to the allocated count,
    //                                 so w is 0 exactly when no meshlet is allocated.
    [[nodiscard]] constexpr TerrainLodMeshletSlot resolveTerrainLodMeshletSlot(const TerrainLodAllocationView& alloc) noexcept
    {
        if (!alloc.isAllocated)
            return {};

        uint32_t surface = 0;
        if (alloc.meshletCount > 0)
        {
            surface = (alloc.surfaceMeshletCount == 0 || alloc.surfaceMeshletCount > alloc.meshletCount)
                ? alloc.meshletCount
                : alloc.surfaceMeshletCount;
        }
        return {alloc.meshletOffset, alloc.meshletCount, alloc.vertexOffset, surface};
    }
}
