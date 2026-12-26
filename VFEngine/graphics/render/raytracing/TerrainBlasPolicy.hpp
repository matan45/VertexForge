#pragma once

#include <cstdint>

// Pure terrain-BLAS decisions of AccelerationStructureManager. Header-only and free of Vulkan so the
// Tests project can pin them (test_terrain_blas_policy.cpp).
namespace render::raytracing
{
    // The terrain geometry a BLAS is (or will be) built from: the tile's finest allocated LOD in the
    // terrain vertex/index buffers, plus TerrainLODAllocation::uploadRevision of that LOD.
    struct TerrainBlasGeometry
    {
        uint32_t vertexOffset = 0;
        uint32_t vertexCount = 0;
        uint32_t indexOffset = 0;
        uint32_t indexCount = 0;
        uint64_t revision = 0;

        friend constexpr bool operator==(const TerrainBlasGeometry&, const TerrainBlasGeometry&) = default;
    };

    // VK-1742: whether a "tile ready" notification needs a (re)build. `current` is the newest geometry
    // the tile has: its queued build if one is waiting, else its built BLAS, else nullptr. Offsets
    // alone are not enough: an edited LOD re-uploaded at the same offsets has new content (a sculpt
    // keeps every count, a hole edit lowers the index count), and the revision is what tells.
    [[nodiscard]] constexpr bool terrainBlasNeedsRebuild(const TerrainBlasGeometry* current,
                                                         const TerrainBlasGeometry& incoming) noexcept
    {
        return current == nullptr || !(*current == incoming);
    }
}
