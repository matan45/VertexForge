#include <doctest.h>
#include "impl/navmesh/NavmeshSourceTracker.hpp"
#include "impl/navigation/ObstaclePlacement.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// ============================================================
// VK-1969: NavmeshSourceTracker finds what has to be built again when a link, an area volume or an
// obstacle changes, and placeObstacle is the one formula for the ground that an obstacle takes.
// ============================================================

namespace
{
    using services::NavmeshArea;
    using services::NavmeshFootprint;
    using services::NavmeshSourceTracker;

    // Each footprint of these tests has its own area, known by the x of its lower corner.
    NavmeshFootprint footprintAt(float x, float tolerance = 0.0f)
    {
        NavmeshFootprint footprint;
        footprint.position = glm::vec3(x, 0.0f, 0.0f);
        footprint.area = {footprint.position, footprint.position + 1.0f};
        footprint.tolerance = tolerance;
        return footprint;
    }

    struct TrackerFixture
    {
        NavmeshSourceTracker tracker;
        std::set<uint64_t> removed;

        // One pass that sees these entities; returns the x of every area to build again, in order.
        std::vector<float> pass(const std::vector<std::pair<uint64_t, std::optional<NavmeshFootprint>>>& seen,
                                const std::set<uint64_t>& added = {})
        {
            std::vector<NavmeshArea> changed;
            for (const auto& [id, footprint] : seen)
                tracker.observe(id, footprint, added.contains(id), changed);
            tracker.endPass([this](uint64_t id) { return removed.contains(id); }, changed);

            std::vector<float> result;
            for (const NavmeshArea& area : changed)
                result.push_back(area.min.x);
            return result;
        }
    };

    using Areas = std::vector<float>;

    bool isNear(const glm::vec3& a, const glm::vec3& b)
    {
        return glm::distance(a, b) < 1e-3f;
    }

    glm::mat4 turned(float degrees)
    {
        return glm::rotate(glm::mat4(1.0f), glm::radians(degrees), glm::vec3(0.0f, 1.0f, 0.0f));
    }
}

TEST_SUITE("NavmeshSourceTracker")
{
    TEST_CASE("an entity that is seen for the first time is in the navmesh, unless it was added")
    {
        TrackerFixture f;
        CHECK((f.pass({{1, footprintAt(10.0f)}, {2, footprintAt(20.0f)}}, {2}) == Areas{20.0f}));
        CHECK(f.pass({{1, footprintAt(10.0f)}, {2, footprintAt(20.0f)}}).empty());

        // One that adds nothing yet changes nothing, also when it is new.
        CHECK(f.pass({{3, std::nullopt}}, {3}).empty());
        CHECK((f.pass({{3, footprintAt(30.0f)}}) == Areas{30.0f}));

        // Said to be added although it is known (switched off and on in one frame): built again.
        CHECK((f.pass({{3, footprintAt(30.0f)}}, {3}) == Areas{30.0f, 30.0f}));
    }

    TEST_CASE("every field that a bake reads counts, for the place before and the one after")
    {
        const std::vector<std::pair<std::string, std::function<void(NavmeshFootprint&)>>> edits{
            {"position", [](NavmeshFootprint& f) { f.position.z += 0.01f; }},
            {"axis 0", [](NavmeshFootprint& f) { f.axes[0].x += 0.01f; }},
            {"axis 1", [](NavmeshFootprint& f) { f.axes[1].y += 0.01f; }},
            {"axis 2", [](NavmeshFootprint& f) { f.axes[2].z += 0.01f; }},
            {"size", [](NavmeshFootprint& f) { f.authoredSize.y += 0.01f; }},
            {"offset", [](NavmeshFootprint& f) { f.authoredOffset.y += 0.01f; }},
            {"radius", [](NavmeshFootprint& f) { f.radius += 0.01f; }},
            {"kind", [](NavmeshFootprint& f) { f.kind += 1; }},
        };
        for (const auto& [name, edit] : edits)
        {
            CAPTURE(name);
            TrackerFixture f;
            REQUIRE(f.pass({{1, footprintAt(10.0f)}}).empty());

            NavmeshFootprint edited = footprintAt(10.0f);
            edited.area.min.x = 11.0f;
            edit(edited);
            CHECK((f.pass({{1, edited}}) == Areas{10.0f, 11.0f}));
            CHECK(f.pass({{1, edited}}).empty());
        }
    }

    TEST_CASE("a move inside the tolerance does not count, but slow steps add up")
    {
        TrackerFixture f;
        REQUIRE(f.pass({{1, footprintAt(10.0f, 0.5f)}}).empty());
        CHECK(f.pass({{1, footprintAt(10.25f, 0.5f)}}).empty());
        CHECK(f.pass({{1, footprintAt(10.5f, 0.5f)}}).empty());
        CHECK((f.pass({{1, footprintAt(10.75f, 0.5f)}}) == Areas{10.0f, 10.75f}));
        CHECK(f.pass({{1, footprintAt(11.0f, 0.5f)}}).empty());

        // The size in the inspector is exact.
        NavmeshFootprint edited = footprintAt(11.0f, 0.5f);
        edited.authoredSize.x = 0.1f;
        CHECK((f.pass({{1, edited}}) == Areas{10.75f, 11.0f}));
    }

    TEST_CASE("an entity that is switched off gives its area back; moved meanwhile, it takes only the new one")
    {
        TrackerFixture f;
        REQUIRE(f.pass({{1, footprintAt(10.0f)}}).empty());
        CHECK((f.pass({{1, std::nullopt}}) == Areas{10.0f}));
        CHECK(f.pass({{1, std::nullopt}}).empty());
        CHECK((f.pass({{1, footprintAt(20.0f)}}) == Areas{20.0f}));
    }

    TEST_CASE("an entity that was removed gives its area back, one that left the memory does not")
    {
        TrackerFixture f;
        REQUIRE(f.pass({{1, footprintAt(10.0f)}, {2, footprintAt(20.0f)}, {3, std::nullopt}}).empty());
        f.removed = {1, 3};
        CHECK((f.pass({}) == Areas{10.0f}));
        CHECK(f.pass({}).empty());

        CHECK(f.pass({{2, footprintAt(20.0f)}}).empty()); // back with its sector
        f.tracker.clear();
        f.removed = {2};
        CHECK(f.pass({}).empty());
    }

    TEST_CASE("the ground of an obstacle follows the whole matrix of its entity")
    {
        components::NavmeshObstacleComponent box;
        box.size = glm::vec3(4.0f, 2.0f, 1.0f);
        box.offset = glm::vec3(3.0f, 0.0f, 0.0f);

        const auto plain = services::placeObstacle(glm::mat4(1.0f), box);
        CHECK(isNear(plain.center, {3.0f, 0.0f, 0.0f}));
        CHECK(isNear(plain.half, {2.0f, 1.0f, 0.5f}));

        // A quarter turn to the left takes +X to -Z.
        const auto quarter = services::placeObstacle(turned(90.0f), box);
        CHECK(isNear(quarter.center, {0.0f, 0.0f, -3.0f}));
        CHECK(isNear(quarter.half, {0.5f, 1.0f, 2.0f}));

        const auto scaled = services::placeObstacle(glm::scale(glm::mat4(1.0f), glm::vec3(2.0f, 1.0f, 3.0f)), box);
        CHECK(isNear(scaled.center, {6.0f, 0.0f, 0.0f}));
        CHECK(isNear(scaled.half, {4.0f, 1.0f, 1.5f}));

        // The two diagonals have the same box around them, but are not the same wall.
        box.offset = glm::vec3(0.0f);
        const auto left = services::placeObstacle(turned(45.0f), box);
        const auto right = services::placeObstacle(turned(-45.0f), box);
        CHECK(isNear(left.half, right.half));
        CHECK_FALSE(isNear(left.axes[0], right.axes[0]));
    }

    TEST_CASE("the size of a cylinder is its radius, and it may turn around its own axis")
    {
        components::NavmeshObstacleComponent tower;
        tower.shape = components::NavmeshObstacleShape::Cylinder;
        tower.size = glm::vec3(3.0f, 8.0f, 1.0f);

        const auto plain = services::placeObstacle(glm::mat4(1.0f), tower);
        CHECK(isNear(plain.half, {3.0f, 4.0f, 3.0f}));

        const auto spun = services::placeObstacle(turned(30.0f), tower);
        CHECK(isNear(spun.half, plain.half));
        for (size_t axis = 0; axis < plain.axes.size(); ++axis)
            CHECK(isNear(spun.axes[axis], plain.axes[axis]));

        // Lying on its side it reaches as far as it was high.
        const glm::mat4 fallen = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(0.0f, 0.0f, 1.0f));
        CHECK(isNear(services::placeObstacle(fallen, tower).half, {4.0f, 3.0f, 3.0f}));
    }
}
