#include <doctest.h>

#include <math/Frustum.hpp>
#include <terrain/TerrainGrid.hpp>
#include <terrain/TerrainTile.hpp>

#include <algorithm>
#include <cstddef>

// The grid clears isVisible of the tiles of the last frame. A tile that was removed in between is freed memory, and the
// editor crashed when a terrain in view streamed out.

TEST_CASE("terrain grid: a visible tile can be removed between two frames")
{
    terrain::TerrainTileConfig config;
    config.resolution = terrain::TileResolution::Low;
    config.worldTileSize = 32.0f;
    terrain::TerrainGrid grid(config);
    grid.setHeightSampler([](float, float) { return 0.0f; });
    constexpr int side = 12;
    for (int x = 0; x < side; ++x)
    {
        for (int z = 0; z < side; ++z)
            grid.addTile({x, z});
    }

    const math::Frustum everything{};
    REQUIRE(grid.getVisibleTiles(everything).size() == side * side);
    std::size_t left = side * side;
    for (int x = 0; x < side; ++x)
    {
        for (int z = 0; z < side; ++z)
            REQUIRE(grid.removeTile({x, z}));
        left -= side;

        const auto visible = grid.getVisibleTiles(everything);
        REQUIRE(visible.size() == left);
        CHECK(std::ranges::all_of(visible, [](const terrain::TerrainTile* tile) { return tile->isVisible; }));
    }
}
