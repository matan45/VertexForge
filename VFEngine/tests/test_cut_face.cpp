#include <doctest.h>
#include <destruction/CutFace.hpp>
#include <destruction/CutFaceGrid.hpp>
#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <utility>
#include <vector>

// VK-1844: the triangles that close a plane cut, from the loose edges the cut leaves.

namespace
{
    using Outline = std::vector<glm::dvec2>;
    constexpr double weldDistance = 1e-5;

    struct Cut
    {
        std::vector<glm::dvec2> points; // two per edge

        // Counterclockwise around what is to be filled, clockwise around a hole.
        Cut& add(const Outline& outline)
        {
            for (size_t i = 0; i < outline.size(); ++i)
                chain({outline[i], outline[(i + 1) % outline.size()]});
            return *this;
        }

        Cut& chain(const Outline& corners)
        {
            for (size_t i = 0; i + 1 < corners.size(); ++i)
                points.insert(points.end(), {corners[i], corners[i + 1]});
            return *this;
        }
    };

    struct Filled
    {
        double area = 0.0;    // the sum of the triangles
        int turned = 0;       // clockwise ones
        int flat = 0;         // without an area
        size_t triangles = 0;
        size_t corners = 0;
        bool closed = true;   // every edge of the cut in one triangle, every other edge in two
    };

    Filled fill(const Cut& cut)
    {
        const destruction::CutFace face = destruction::fillCutFace(cut.points, weldDistance);
        Filled filled;
        filled.triangles = face.triangles.size() / 3;
        filled.corners = face.corners.size();
        std::map<std::pair<uint32_t, uint32_t>, int> balance;
        const auto use = [&](uint32_t from, uint32_t to, int count)
        {
            balance[{from, to}] += count;
            balance[{to, from}] -= count;
        };
        for (size_t i = 0; i + 2 < face.triangles.size(); i += 3)
        {
            const uint32_t corners[3] = {face.triangles[i], face.triangles[i + 1], face.triangles[i + 2]};
            const glm::dvec2 a = cut.points[face.corners[corners[0]]];
            const glm::dvec2 b = cut.points[face.corners[corners[1]]] - a;
            const glm::dvec2 c = cut.points[face.corners[corners[2]]] - a;
            const double area = (b.x * c.y - b.y * c.x) * 0.5;
            filled.area += area;
            filled.turned += area < -1e-9;
            filled.flat += std::abs(area) <= 1e-9;
            for (int k = 0; k < 3; ++k)
                use(corners[k], corners[(k + 1) % 3], 1);
        }
        for (size_t i = 0; i + 1 < face.cornerOf.size(); i += 2)
            use(face.cornerOf[i], face.cornerOf[i + 1], -1);
        filled.closed = std::ranges::all_of(balance, [](const auto& edge) { return edge.second == 0; });
        return filled;
    }

    Outline square(double x, double y, double size)
    {
        return {{x, y}, {x + size, y}, {x + size, y + size}, {x, y + size}};
    }

    Outline reversed(Outline outline)
    {
        std::ranges::reverse(outline);
        return outline;
    }

    // `count` x `count` points, `step` apart.
    void addCluster(std::vector<glm::dvec2>& points, const glm::dvec2& corner, double step, int count)
    {
        for (int y = 0; y < count; ++y)
            for (int x = 0; x < count; ++x)
                points.push_back(corner + glm::dvec2(x, y) * step);
    }

    destruction::CutFaceGrid gridOf(const std::vector<glm::dvec2>& points)
    {
        destruction::CutFaceGrid grid(points);
        for (uint32_t i = 0; i < points.size(); ++i)
            grid.add(i, points[i]);
        return grid;
    }

    struct Neighbour
    {
        double distance = std::numeric_limits<double>::infinity();
        size_t visits = 0;
    };

    Neighbour nearestOther(const destruction::CutFaceGrid& grid, const std::vector<glm::dvec2>& points, uint32_t point)
    {
        Neighbour nearest;
        grid.visitAround(points[point],
            [&](uint32_t other)
            {
                ++nearest.visits;
                if (other != point)
                    nearest.distance = std::min(nearest.distance, glm::distance(points[point], points[other]));
            },
            [&](double radius) { return nearest.distance < radius; });
        return nearest;
    }
}

TEST_SUITE("CutFace")
{
    TEST_CASE("VK-1844: a square, its edges in any order and slightly apart")
    {
        Cut cut;
        cut.chain({{1, 1}, {0, 1}}).chain({{0, 0}, {1, 1e-7}}).chain({{0, 1}, {1e-7, 0}}).chain({{1, 0}, {1, 1}});
        const Filled filled = fill(cut);
        CHECK(filled.corners == 4);
        CHECK(filled.triangles == 2);
        CHECK(filled.area == doctest::Approx(1.0));
        CHECK(filled.turned == 0);
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1844: a corner in the middle of a side is used too")
    {
        // The triangle beside the cap ends there. Without it the cap would leave a crack.
        const Filled filled = fill(Cut().add({{0, 0}, {1, 0}, {2, 0}, {2, 1}, {2, 2}, {0, 2}}));
        CHECK(filled.triangles == 4); // corners - 2
        CHECK(filled.flat == 0);
        CHECK(filled.turned == 0);
        CHECK(filled.area == doctest::Approx(4.0));
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1844: a notch stays open")
    {
        // A U: 3 x 2 without the 1 x 1 between its arms. A fan from its first corner covers the notch.
        const Filled filled = fill(Cut().add({{0, 0}, {3, 0}, {3, 2}, {2, 2}, {2, 1}, {1, 1}, {1, 2}, {0, 2}}));
        CHECK(filled.triangles == 6);
        CHECK(filled.turned == 0);
        CHECK(filled.area == doctest::Approx(5.0));
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1844: holes stay open")
    {
        SUBCASE("two of them")
        {
            const Filled filled =
                fill(Cut().add(square(0, 0, 5)).add(reversed(square(1, 1, 1))).add(reversed(square(3, 2, 1))));
            CHECK(filled.turned == 0);
            CHECK(filled.area == doctest::Approx(25.0 - 2.0));
            CHECK(filled.closed);
        }
        SUBCASE("one that touches the outline in a corner")
        {
            const Filled filled =
                fill(Cut().add({{0, 0}, {2, 0}, {4, 0}, {4, 4}, {0, 4}}).add({{2, 0}, {1, 1}, {2, 2}, {3, 1}}));
            CHECK(filled.turned == 0);
            CHECK(filled.area == doctest::Approx(16.0 - 2.0));
            CHECK(filled.closed);
        }
        SUBCASE("with something in it")
        {
            const Filled filled =
                fill(Cut().add(square(0, 0, 5)).add(reversed(square(1, 1, 3))).add(square(2, 2, 1)));
            CHECK(filled.turned == 0);
            CHECK(filled.area == doctest::Approx(25.0 - 9.0 + 1.0));
            CHECK(filled.closed);
        }
    }

    TEST_CASE("VK-1844: several outlines")
    {
        SUBCASE("apart")
        {
            const Filled filled = fill(Cut().add(square(0, 0, 1)).add(square(3, 0, 2)));
            CHECK(filled.triangles == 4);
            CHECK(filled.area == doctest::Approx(5.0));
            CHECK(filled.closed);
        }
        SUBCASE("that touch in a corner")
        {
            const Filled filled = fill(Cut().add(square(0, 0, 1)).add(square(1, 1, 1)));
            CHECK(filled.triangles == 4);
            CHECK(filled.turned == 0);
            CHECK(filled.area == doctest::Approx(2.0));
            CHECK(filled.closed);
        }
        SUBCASE("that share a side")
        {
            // The edge between them runs both ways, so it is no edge of the area: 6 corners around 2 x 1.
            const Filled filled = fill(Cut().add(square(0, 0, 1)).add(square(1, 0, 1)));
            CHECK(filled.triangles == 4);
            CHECK(filled.flat == 0);
            CHECK(filled.area == doctest::Approx(2.0));
            CHECK(filled.closed);
        }
    }

    TEST_CASE("VK-1844: an outline that runs the other way round is filled facing the other way")
    {
        const Filled filled = fill(Cut().add(reversed(square(0, 0, 1)))); // a mesh that is inside out
        CHECK(filled.triangles == 2);
        CHECK(filled.turned == 2);
        CHECK(filled.area == doctest::Approx(-1.0));
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1844: edges that form no outline")
    {
        SUBCASE("three sides of a square are closed by a straight line")
        {
            const Filled filled = fill(Cut().chain({{0, 1}, {0, 0}, {1, 0}, {1, 1}}));
            CHECK(filled.triangles == 2);
            CHECK(filled.turned == 0);
            CHECK(filled.area == doctest::Approx(1.0));
            CHECK_FALSE(filled.closed);
        }
        SUBCASE("a straight line has nothing to fill")
        {
            CHECK(fill(Cut().chain({{0, 0}, {1, 1}, {2, 2}, {5, 5}})).triangles == 0);
        }
        SUBCASE("a sheet that is there from both sides")
        {
            CHECK(fill(Cut().chain({{0, 0}, {1, 0}, {1, 1}}).chain({{1, 1}, {1, 0}, {0, 0}})).triangles == 0);
        }
        SUBCASE("nothing, or no numbers")
        {
            CHECK(fill(Cut()).triangles == 0);
            const double nan = std::numeric_limits<double>::quiet_NaN();
            CHECK(fill(Cut().add({{0, 0}, {nan, 0}, {1, 1}})).triangles == 0);
        }
    }

    // Every hole was tested against the whole outline and every other hole, which took 10 seconds for each of the
    // first two cuts in an optimized build. No time is checked here: a relapse shows as a test that seems to hang.
    TEST_CASE("VK-1957: a cut through a grating with thousands of holes")
    {
        constexpr int size = 60;
        glm::dvec2 axis(1.0, 0.0);
        double wall = size;
        Outline window;
        SUBCASE("in line with the axes") {}
        SUBCASE("turned") { axis = {0.8, 0.6}; }
        SUBCASE("in a corner of a large wall, with a window far away")
        {
            wall = 100.0 * size;
            window = square(5000, 5000, 400);
        }
        const auto placed = [&](Outline outline)
        {
            for (glm::dvec2& p : outline)
                p = {axis.x * p.x - axis.y * p.y, axis.y * p.x + axis.x * p.y};
            return outline;
        };
        Cut cut;
        cut.add(placed(square(0, 0, wall))).add(reversed(window));
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                cut.add(placed(reversed(square(x + 0.25, y + 0.25, 0.5))));

        const Filled filled = fill(cut);
        const size_t holes = size * size + (window.empty() ? 0 : 1);
        CHECK(filled.corners == 4 + holes * 4);
        CHECK(filled.triangles == 4 + holes * 4 + holes * 2 - 2); // a cut to each hole adds two corners
        CHECK(wall * wall - filled.area == doctest::Approx(size * size * 0.25 + (window.empty() ? 0.0 : 400.0 * 400.0)));
        CHECK(filled.turned == 0);
        CHECK(filled.flat == 0);
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1957: an area that touches the hole it lies in")
    {
        // Both areas have a hole of their own, and (2, 2) is a corner of both. What the first one leaves behind must
        // not reach the second one.
        const Filled filled = fill(Cut()
            .add({{2, 2}, {6, 3}, {6, 6}, {3, 6}}).add(reversed(square(4, 4, 1)))
            .add(square(0, 0, 10)).add(reversed(square(2, 2, 6))));
        CHECK(filled.triangles == 8 + 8);
        CHECK(filled.area == doctest::Approx((12.0 - 1.0) + (100.0 - 36.0)));
        CHECK(filled.turned == 0);
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1957: a hole that cannot be joined does not hide the outline from the ones behind it")
    {
        // The right corner of the diamond is inside of the square of size 2, so nothing can be seen from it. The diamond
        // is filled on its own, with two triangles the other way round. The square in the diamond is joined.
        const Filled filled = fill(Cut().add(square(0, 0, 10)).add(reversed(square(8.5, 1, 1)))
            .add(reversed(square(6.5, 4, 2))).add({{7, 5}, {4, 2}, {1, 5}, {4, 8}}).add(reversed(square(3.5, 4.5, 1))));
        CHECK(filled.turned == 2);
        CHECK(filled.area == doctest::Approx(100.0 - 1.0 - 4.0 - 18.0 - 1.0));
        CHECK(filled.closed);
    }

    TEST_CASE("VK-1957: the grid of a cut never looks at everything, wherever the holes are")
    {
        std::vector<glm::dvec2> points{{0, 0}, {6000, 0}, {6000, 6000}, {0, 6000}, {100, 200}};
        SUBCASE("spread out") { addCluster(points, {50, 50}, 100.0, 59); }
        SUBCASE("in one place") { addCluster(points, {3000, 3000}, 1.0, 60); }
        SUBCASE("in two places")
        {
            addCluster(points, {200, 300}, 1.0, 42);
            addCluster(points, {5000, 5000}, 1.0, 42);
        }
        SUBCASE("in smaller and smaller places")
        {
            for (const double step : {100.0, 1.0, 0.01, 0.0001})
                addCluster(points, {step, step}, step, 30);
        }

        const destruction::CutFaceGrid grid = gridOf(points);
        size_t visits = 0;
        for (uint32_t i = 5; i < points.size(); ++i)
        {
            const Neighbour nearest = nearestOther(grid, points, i);
            visits += nearest.visits;
            const glm::dvec2 side(nearest.distance, 0.0);
            grid.any(std::array{points[i], points[i] + side, points[i] + glm::dvec2(0.0, side.x)}, 0.0, [&](uint32_t)
            {
                ++visits;
                return false;
            });
        }
        CHECK(visits < 60 * points.size()); // 26 to 40 each
    }

    TEST_CASE("VK-1957: the grid of a cut finds everything that is near")
    {
        std::mt19937 random(1957);
        const auto number = [&](double scale) { return static_cast<double>(random() % 1000) * 0.001 * scale; };
        for (const double scale : {1.0, 0.001})
        {
            CAPTURE(scale);
            std::vector<glm::dvec2> points;
            for (int i = 0; i < 300; ++i)
                points.emplace_back(number(i % 10 ? scale : 1.0), number(i % 10 ? scale : 1.0));
            const destruction::CutFaceGrid grid = gridOf(points);
            destruction::CutFaceGrid lines(points);
            for (uint32_t i = 0; i + 1 < points.size(); i += 2)
                lines.add(i, points[i], points[i + 1], 0.0);

            int missedNeighbours = 0;
            int missedPoints = 0;
            int missedLines = 0;
            for (uint32_t i = 0; i < points.size(); ++i)
            {
                double distance = std::numeric_limits<double>::infinity();
                for (uint32_t other = 0; other < points.size(); ++other)
                    if (other != i) distance = std::min(distance, glm::distance(points[i], points[other]));
                missedNeighbours += nearestOther(grid, points, i).distance != distance;

                const std::array triangle{points[i], points[random() % points.size()], points[random() % points.size()]};
                const auto turn = [](const glm::dvec2& a, const glm::dvec2& b, const glm::dvec2& c)
                {
                    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
                };
                std::vector<bool> visited(points.size(), false);
                const auto visit = [&](uint32_t entry)
                {
                    visited[entry] = true;
                    return false;
                };
                grid.any(triangle, 0.0, visit);
                for (uint32_t other = 0; other < points.size(); ++other)
                {
                    const double ab = turn(triangle[0], triangle[1], points[other]);
                    const double bc = turn(triangle[1], triangle[2], points[other]);
                    const double ca = turn(triangle[2], triangle[0], points[other]);
                    missedPoints += ((ab > 0 && bc > 0 && ca > 0) || (ab < 0 && bc < 0 && ca < 0)) && !visited[other];
                }

                visited.assign(points.size(), false);
                const glm::dvec2& a = triangle[0];
                const glm::dvec2& b = triangle[1];
                lines.any(std::array{a, b}, 0.0, visit);
                for (uint32_t line = 0; line + 1 < points.size(); line += 2)
                    missedLines += turn(a, b, points[line]) * turn(a, b, points[line + 1]) < 0.0 &&
                        turn(points[line], points[line + 1], a) * turn(points[line], points[line + 1], b) < 0.0 &&
                        !visited[line];

                visited.assign(points.size(), false);
                const double margin = 0.0105 * scale;
                grid.any(std::array{a, b}, margin, visit);
                for (uint32_t other = 0; other < points.size(); ++other)
                {
                    const double along = glm::dot(points[other] - a, b - a) / glm::dot(b - a, b - a);
                    const glm::dvec2 nearest = a + (b - a) * glm::clamp(along, 0.0, 1.0);
                    missedPoints += glm::distance(points[other], nearest) < margin && !visited[other];
                }
            }
            CHECK(missedNeighbours == 0);
            CHECK(missedPoints == 0);
            CHECK(missedLines == 0);
        }
    }
}
