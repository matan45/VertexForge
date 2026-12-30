#include <doctest.h>

#include "test_world_service_fixture.hpp"

// VK-1818: GetStreamingRingQuery is the view of the streaming overlay in vectors of its own. The overlay's own
// snapshot points into buffers that belong to its one consumer, so the new query must leave them alone.

using world_test::WorldServiceFixture;

namespace
{
    namespace we = events::world;

    we::StreamingRing queryRing(int32_t maxRadius = 64)
    {
        we::GetStreamingRingQuery query;
        query.maxRadius = maxRadius;
        return events::EventDispatcher::instance().query(query);
    }
}

TEST_SUITE("StreamingRingQuery")
{
    TEST_CASE("VK-1818: the ring by value")
    {
        WorldServiceFixture f("VertexForge_VK1818_Ring");
        f.createWorld(); // unload radius 5
        f.createEntity("Rock", glm::vec3(250.0f, 0.0f, 150.0f));
        f.updateFrames(1);

        const we::StreamingRing ring = queryRing();
        CHECK(ring.summary.valid);
        CHECK(ring.summary.center == world::SectorCoord(0, 0));
        CHECK(ring.summary.radius == 7); // unload radius + 2
        CHECK_FALSE(ring.summary.radiusClamped);
        CHECK(ring.summary.cellCount == 225);
        REQUIRE(ring.cells.size() == 225); // 15 x 15
        CHECK(ring.summary.sourceCount == 1);
        REQUIRE(ring.sources.size() == 1);
        CHECK(ring.sources[0].isCamera);
        // They would point into vectors that this result was moved or copied from.
        CHECK(ring.summary.cells == nullptr);
        CHECK(ring.summary.sources == nullptr);

        // Row-major, north first: row 7 - 1, column 7 + 2.
        const we::StreamingOverlayCell& rock = ring.cells[6 * 15 + 9];
        CHECK(rock.coord == world::SectorCoord(2, 1));
        CHECK(rock.exists);
        CHECK(rock.dirty);
        CHECK(rock.state == world::SectorState::Loaded);
        CHECK_FALSE(ring.cells[0].exists);
    }

    TEST_CASE("VK-1818: the ring query leaves the overlay's snapshot alone")
    {
        WorldServiceFixture f("VertexForge_VK1818_Overlay");
        f.createWorld();
        f.updateFrames(1);

        const auto overlay = events::EventDispatcher::instance().query(we::GetStreamingOverlaySnapshotQuery{});
        REQUIRE(overlay.valid);
        REQUIRE(overlay.cellCount == 225);
        REQUIRE(overlay.cells != nullptr);

        const we::StreamingRing small = queryRing(2);
        CHECK(small.cells.size() == 25);
        CHECK(small.summary.radiusClamped);
        CHECK(queryRing().cells.size() == 225);

        CHECK(overlay.cells[0].coord == world::SectorCoord(-7, 7));
        CHECK(overlay.cells[224].coord == world::SectorCoord(7, -7));
        REQUIRE(overlay.sourceCount == 1);
        CHECK(overlay.sources[0].isCamera);
    }

    TEST_CASE("VK-1818: there is no ring without a world")
    {
        WorldServiceFixture f("VertexForge_VK1818_NoWorld");
        const we::StreamingRing ring = queryRing();
        CHECK_FALSE(ring.summary.valid);
        CHECK(ring.cells.empty());
        CHECK(ring.sources.empty());
    }
}
