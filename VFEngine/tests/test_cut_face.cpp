#include <doctest.h>
#include <destruction/CutFace.hpp>
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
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
}
