#include <doctest.h>
#include <render/raytracing/TerrainBlasPolicy.hpp>

// VK-1742: whether a terrain "tile ready" notification (re)builds the tile's BLAS.

using render::raytracing::TerrainBlasGeometry;
using render::raytracing::terrainBlasNeedsRebuild;

TEST_SUITE("TerrainBlasPolicy")
{
    TEST_CASE("a tile without a BLAS or a queued build gets one")
    {
        CHECK(terrainBlasNeedsRebuild(nullptr, TerrainBlasGeometry{100, 900, 2000, 5000, 1}));
    }

    TEST_CASE("unchanged geometry skips the rebuild")
    {
        const TerrainBlasGeometry built{100, 900, 2000, 5000, 7};
        const TerrainBlasGeometry again = built; // e.g. a coarser LOD was uploaded, the finest is unchanged
        CHECK_FALSE(terrainBlasNeedsRebuild(&built, again));
    }

    TEST_CASE("a hole edit re-uploaded at the same offsets rebuilds")
    {
        const TerrainBlasGeometry built{100, 900, 2000, 5000, 7};

        // Same offsets, fewer indices (holes delete triangles), new upload revision.
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 900, 2000, 4400, 8}));
        // Same offsets and counts (a sculpt moves vertices only), new upload revision.
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 900, 2000, 5000, 8}));
    }

    TEST_CASE("any change of range or revision rebuilds")
    {
        const TerrainBlasGeometry built{100, 900, 2000, 5000, 7};
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{101, 900, 2000, 5000, 7}));
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 901, 2000, 5000, 7}));
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 900, 2001, 5000, 7}));
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 900, 2000, 5001, 7}));
        CHECK(terrainBlasNeedsRebuild(&built, TerrainBlasGeometry{100, 900, 2000, 5000, 6}));
    }
}
