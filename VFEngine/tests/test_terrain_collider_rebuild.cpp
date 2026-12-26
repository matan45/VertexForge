#include <doctest.h>
#include <physics/TerrainColliderBuildTickets.hpp>
#include <terrain/TerrainSeamColliderTiles.hpp>

#include <algorithm>
#include <vector>

// VK-1745: terrain collider rebuilds after an edit. The build tickets decide which async build of a tile
// may install its shape (PhysicsTerrainManager::pollColliderCompletions); the seam rule decides which
// tiles an edit owes a rebuild (editor brushes and the runtime edit drain).

using core::physics::TerrainColliderBuildTickets;

TEST_SUITE("TerrainColliderRebuild")
{
    TEST_CASE("a build superseded by a newer one of the same tile is dropped, whatever finishes first")
    {
        TerrainColliderBuildTickets tickets;
        const auto tile = 42ull;

        const uint64_t stale = tickets.issue(tile);   // e.g. a streaming / physics-LOD build
        const uint64_t fresh = tickets.issue(tile);   // the brush rebuild after the edit
        CHECK(tickets.isPending(tile));

        // The older build finishes first: it must not install its pre-edit shape.
        CHECK_FALSE(tickets.complete(tile, stale));
        CHECK(tickets.isPending(tile));

        // The newer build still counts and completes the tile.
        CHECK(tickets.complete(tile, fresh));
        CHECK_FALSE(tickets.isPending(tile));
    }

    TEST_CASE("the newer build finishing first leaves nothing for the older one")
    {
        TerrainColliderBuildTickets tickets;
        const uint64_t stale = tickets.issue(7);
        const uint64_t fresh = tickets.issue(7);
        CHECK(tickets.complete(7, fresh));
        CHECK_FALSE(tickets.complete(7, stale));
    }

    TEST_CASE("a cancelled tile drops its build, and a later build of it counts again")
    {
        TerrainColliderBuildTickets tickets;
        const uint64_t first = tickets.issue(3);
        tickets.cancel(3); // streamed out
        CHECK_FALSE(tickets.isPending(3));
        CHECK_FALSE(tickets.complete(3, first));

        const uint64_t second = tickets.issue(3);
        CHECK(second != first);
        CHECK(tickets.complete(3, second));
    }

    TEST_CASE("tiles are independent, and clear() does not reuse tickets")
    {
        TerrainColliderBuildTickets tickets;
        const uint64_t a = tickets.issue(1);
        const uint64_t b = tickets.issue(2);
        CHECK(tickets.complete(2, b));
        CHECK(tickets.isPending(1));

        tickets.clear();
        CHECK_FALSE(tickets.complete(1, a));
        const uint64_t c = tickets.issue(1);
        CHECK(c > b);
    }

    TEST_CASE("a height edit owes its tiles and the +X / +Z neighbours the seam weld writes")
    {
        const std::vector<terrain::TileCoord> owed =
            terrain::seamColliderTiles({{0, 0}, {1, 0}}, terrain::SeamWeld::Heights);
        const std::vector<terrain::TileCoord> expected = {{0, 0}, {1, 0}, {0, 1}, {2, 0}, {1, 1}};
        CHECK(owed == expected);
    }

    TEST_CASE("a hole edit owes its tiles and all four neighbours, each once")
    {
        std::vector<terrain::TileCoord> owed;
        terrain::appendSeamColliderTiles(owed, {{5, 5}}, terrain::SeamWeld::Holes);
        const std::vector<terrain::TileCoord> expected = {{5, 5}, {6, 5}, {4, 5}, {5, 6}, {5, 4}};
        CHECK(owed == expected);

        // Appending more keeps what is there and adds only new tiles.
        terrain::appendSeamColliderTiles(owed, {{6, 5}}, terrain::SeamWeld::Heights);
        CHECK(owed.size() == 7); // + (7,5) and (6,6); (6,5) is already listed
        CHECK(std::count(owed.begin(), owed.end(), terrain::TileCoord{6, 5}) == 1);
    }
}
