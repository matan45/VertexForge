#include <doctest.h>
#include <destruction/DestructionTypes.hpp>
#include <destruction/VoronoiFracture.hpp>
#include "test_destruction_helpers.hpp"
#include <glm/gtc/constants.hpp>
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <unordered_set>
#include <utility>
#include <vector>

// VK-1844: what the pieces of a solid must be. Corners are compared by position, as a hard-edged mesh has several
// vertices in each.
namespace
{
    constexpr float cornerDistance = 1e-4f;

    struct Edges
    {
        std::vector<glm::vec3> corners;
        std::map<std::pair<uint32_t, uint32_t>, int> uses; // directed
    };

    Edges edgesOf(const resource::LODLevel& lod)
    {
        Edges edges;
        std::vector<uint32_t> cornerOf;
        for (const auto& vertex : lod.vertices)
        {
            const auto found = std::ranges::find_if(edges.corners, [&](const glm::vec3& corner)
            {
                return glm::distance(corner, vertex.position) <= cornerDistance;
            });
            cornerOf.push_back(static_cast<uint32_t>(found - edges.corners.begin()));
            if (found == edges.corners.end())
                edges.corners.push_back(vertex.position);
        }
        for (size_t i = 0; i + 2 < lod.indices.size(); i += 3)
        {
            const uint32_t corners[3] = {cornerOf[lod.indices[i]], cornerOf[lod.indices[i + 1]],
                                         cornerOf[lod.indices[i + 2]]};
            if (corners[0] == corners[1] || corners[1] == corners[2] || corners[2] == corners[0])
                continue;
            for (int k = 0; k < 3; ++k)
                ++edges.uses[{corners[k], corners[(k + 1) % 3]}];
        }
        return edges;
    }

    // The edges that are not used exactly once in each direction.
    std::vector<std::pair<glm::vec3, glm::vec3>> openEdges(const resource::LODLevel& lod)
    {
        const Edges edges = edgesOf(lod);
        std::vector<std::pair<glm::vec3, glm::vec3>> open;
        for (const auto& [edge, uses] : edges.uses)
        {
            const auto back = edges.uses.find({edge.second, edge.first});
            if (uses != 1 || back == edges.uses.end() || back->second != 1)
                open.emplace_back(edges.corners[edge.first], edges.corners[edge.second]);
        }
        return open;
    }

    // Signed: a piece that is wound inside out counts negative.
    double volumeOf(const resource::LODLevel& lod)
    {
        double volume = 0.0;
        for (size_t i = 0; i + 2 < lod.indices.size(); i += 3)
        {
            const glm::dvec3 a(lod.vertices[lod.indices[i]].position);
            const glm::dvec3 b(lod.vertices[lod.indices[i + 1]].position);
            const glm::dvec3 c(lod.vertices[lod.indices[i + 2]].position);
            volume += glm::dot(a, glm::cross(b, c)) / 6.0;
        }
        return volume;
    }

    struct Box
    {
        glm::vec3 min{std::numeric_limits<float>::infinity()};
        glm::vec3 max{-std::numeric_limits<float>::infinity()};
    };

    Box boxOf(const resource::LODLevel& lod)
    {
        Box box;
        for (const uint32_t index : lod.indices)
        {
            box.min = glm::min(box.min, lod.vertices[index].position);
            box.max = glm::max(box.max, lod.vertices[index].position);
        }
        return box;
    }

    // Triangles that face the other way than their vertices say. Needles have no direction worth comparing.
    int turnedTriangles(const resource::LODLevel& lod)
    {
        int turned = 0;
        for (size_t i = 0; i + 2 < lod.indices.size(); i += 3)
        {
            const auto& vertex = lod.vertices[lod.indices[i]];
            const glm::vec3 area = glm::cross(lod.vertices[lod.indices[i + 1]].position - vertex.position,
                                              lod.vertices[lod.indices[i + 2]].position - vertex.position);
            if (glm::length(area) > 1e-5f && glm::dot(area, vertex.normal) <= 0.0f)
                ++turned;
        }
        return turned;
    }

    void addQuad(resource::LODLevel& lod, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d)
    {
        const auto base = static_cast<uint32_t>(lod.vertices.size());
        const glm::vec3 normal = glm::normalize(glm::cross(b - a, c - a));
        for (const glm::vec3& position : {a, b, c, d})
        {
            resource::Vertex vertex{};
            vertex.position = position;
            vertex.normal = normal;
            lod.vertices.push_back(vertex);
        }
        for (const uint32_t offset : {0u, 1u, 2u, 0u, 2u, 3u})
            lod.indices.push_back(base + offset);
    }

    enum class Side { Out, In };

    // Hard-edged. Side::In makes the walls of a cavity.
    void addBox(resource::LODLevel& lod, const glm::vec3& min, const glm::vec3& max, Side side = Side::Out,
                bool lid = true)
    {
        const auto corner = [&](int i)
        {
            return glm::vec3((i & 1) ? max.x : min.x, (i & 2) ? max.y : min.y, (i & 4) ? max.z : min.z);
        };
        constexpr int faces[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {0, 4, 6, 2}, {1, 3, 7, 5}, {2, 6, 7, 3}};
        for (int i = 0; i < (lid ? 6 : 5); ++i) // the last one faces +Y
        {
            const auto& f = faces[i];
            if (side == Side::Out)
                addQuad(lod, corner(f[0]), corner(f[1]), corner(f[2]), corner(f[3]));
            else
                addQuad(lod, corner(f[3]), corner(f[2]), corner(f[1]), corner(f[0]));
        }
    }

    resource::MeshData meshOf(resource::LODLevel lod)
    {
        resource::MeshData mesh;
        mesh.lodLevels.push_back(std::move(lod));
        return mesh;
    }

    // From -1 to 1, four vertices per side.
    resource::MeshData makeHardCube()
    {
        resource::LODLevel lod;
        addBox(lod, glm::vec3(-1.0f), glm::vec3(1.0f));
        return meshOf(std::move(lod));
    }

    resource::MeshData makeWeldedCube()
    {
        const resource::LODLevel hard = makeHardCube().lodLevels[0];
        resource::LODLevel lod;
        for (const uint32_t index : hard.indices)
        {
            const glm::vec3 position = hard.vertices[index].position;
            auto same = std::ranges::find(lod.vertices, position, &resource::Vertex::position);
            if (same == lod.vertices.end())
            {
                resource::Vertex vertex{};
                vertex.position = position;
                vertex.normal = glm::normalize(position);
                same = lod.vertices.insert(lod.vertices.end(), vertex);
            }
            lod.indices.push_back(static_cast<uint32_t>(same - lod.vertices.begin()));
        }
        return meshOf(std::move(lod));
    }

    destruction::FractureConfig cells(uint32_t count, uint32_t seed)
    {
        destruction::FractureConfig config;
        config.cellCount = count;
        config.randomSeed = seed;
        return config;
    }

    // Closed, wound outwards, its centre of mass inside its box.
    void checkSolid(const destruction::FragmentData& piece)
    {
        const auto& lod = piece.mesh.lodLevels[0];
        CHECK(openEdges(lod).empty());
        CHECK(turnedTriangles(lod) == 0);
        CHECK(volumeOf(lod) == doctest::Approx(piece.volume).epsilon(0.001));
        CHECK(piece.volume > 0.0f);
        const Box box = boxOf(lod);
        CHECK(glm::all(glm::greaterThan(piece.centerOfMass, box.min)));
        CHECK(glm::all(glm::lessThan(piece.centerOfMass, box.max)));
    }

    double checkSolids(const destruction::FractureResult& result)
    {
        REQUIRE(result.success);
        double volume = 0.0;
        for (size_t i = 0; i < result.fragments.size(); ++i)
        {
            CAPTURE(i);
            checkSolid(result.fragments[i]);
            volume += volumeOf(result.fragments[i].mesh.lodLevels[0]);
        }
        return volume;
    }
}

// ============================================================
// VoronoiFracture tests
// ============================================================

TEST_SUITE("VoronoiFracture") {

TEST_CASE("fracture: empty mesh returns error") {
    resource::MeshData emptyMesh;
    emptyMesh.name = "empty";

    destruction::FractureConfig config;
    config.cellCount = 5;

    auto result = destruction::VoronoiFracture::fracture(emptyMesh, config);

    CHECK_FALSE(result.success);
    CHECK_FALSE(result.errorMessage.empty());
}

TEST_CASE("fracture: cellCount < 2 returns error") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 1;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK_FALSE(result.success);
    CHECK_FALSE(result.errorMessage.empty());
}

TEST_CASE("fracture: cube with 2 cells produces 2 fragments") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 2;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);
    CHECK(result.fragments.size() == 2);

    for (const auto& frag : result.fragments)
    {
        CHECK_FALSE(frag.mesh.lodLevels.empty());
        CHECK(frag.mesh.lodLevels[0].vertices.size() > 0);
        CHECK(frag.mesh.lodLevels[0].indices.size() >= 3);
        CHECK(frag.mesh.lodLevels[0].indices.size() % 3 == 0);
    }
}

TEST_CASE("fracture: cube with 5 cells produces multiple fragments") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 5;
    config.randomSeed = 123;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);
    CHECK(result.fragments.size() >= 2);
    CHECK(result.fragments.size() <= 5);
}

TEST_CASE("fracture: fragments have finite center of mass") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 4;
    config.randomSeed = 7;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);

    for (const auto& frag : result.fragments)
    {
        CHECK(std::isfinite(frag.centerOfMass.x));
        CHECK(std::isfinite(frag.centerOfMass.y));
        CHECK(std::isfinite(frag.centerOfMass.z));
    }
}

TEST_CASE("fracture: fragments have positive volume") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 3;
    config.randomSeed = 99;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);

    for (const auto& frag : result.fragments)
    {
        CHECK(frag.volume > 0.0f);
    }
}

TEST_CASE("fracture: fragments are named sequentially") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 4;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);

    for (size_t i = 0; i < result.fragments.size(); ++i)
    {
        CHECK(result.fragments[i].mesh.name == "fragment_" + std::to_string(i));
    }
}

TEST_CASE("fracture: connectivity graph has bidirectional neighbors") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 5;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);

    // If fragment A lists B as neighbor, B should list A as neighbor
    for (uint32_t i = 0; i < static_cast<uint32_t>(result.fragments.size()); ++i)
    {
        for (const auto& neighbor : result.fragments[i].neighbors)
        {
            uint32_t j = neighbor.neighborIndex;
            CHECK(j < result.fragments.size());

            bool found = false;
            for (const auto& reverseNeighbor : result.fragments[j].neighbors)
            {
                if (reverseNeighbor.neighborIndex == i)
                {
                    found = true;
                    break;
                }
            }
            CHECK(found);
        }
    }
}

TEST_CASE("fracture: deterministic with same random seed") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 4;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    auto result1 = destruction::VoronoiFracture::fracture(cube, config);
    auto result2 = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result1.success);
    CHECK(result2.success);
    CHECK(result1.fragments.size() == result2.fragments.size());

    for (size_t i = 0; i < result1.fragments.size(); ++i)
    {
        const auto& lod1 = result1.fragments[i].mesh.lodLevels[0];
        const auto& lod2 = result2.fragments[i].mesh.lodLevels[0];

        CHECK(lod1.vertices.size() == lod2.vertices.size());
        CHECK(lod1.indices.size() == lod2.indices.size());
    }
}

TEST_CASE("fracture: different seeds produce different results") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config1;
    config1.cellCount = 4;
    config1.randomSeed = 42;
    config1.generateConvexHulls = false;

    destruction::FractureConfig config2;
    config2.cellCount = 4;
    config2.randomSeed = 999;
    config2.generateConvexHulls = false;

    auto result1 = destruction::VoronoiFracture::fracture(cube, config1);
    auto result2 = destruction::VoronoiFracture::fracture(cube, config2);

    CHECK(result1.success);
    CHECK(result2.success);

    // With different seeds, at least one fragment should differ in vertex count
    bool anyDifferent = false;
    if (result1.fragments.size() != result2.fragments.size())
    {
        anyDifferent = true;
    }
    else
    {
        for (size_t i = 0; i < result1.fragments.size(); ++i)
        {
            if (result1.fragments[i].mesh.lodLevels[0].vertices.size() !=
                result2.fragments[i].mesh.lodLevels[0].vertices.size())
            {
                anyDifferent = true;
                break;
            }
        }
    }
    CHECK(anyDifferent);
}

TEST_CASE("fracture: cancellation stops early") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 20;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    std::atomic<bool> cancel{true};
    auto result = destruction::VoronoiFracture::fracture(cube, config, nullptr, &cancel);

    CHECK_FALSE(result.success);
    CHECK(result.errorMessage == "Cancelled");
}

TEST_CASE("fracture: progress callback is invoked") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 3;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    float lastProgress = -1.0f;
    int callCount = 0;

    auto callback = [&](float progress, std::string_view)
    {
        CHECK(progress >= lastProgress);
        lastProgress = progress;
        ++callCount;
    };

    auto result = destruction::VoronoiFracture::fracture(cube, config, callback);

    CHECK(result.success);
    CHECK(callCount > 0);
    CHECK(lastProgress == doctest::Approx(1.0f));
}

TEST_CASE("fracture: clustered seed distribution works") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 6;
    config.randomSeed = 42;
    config.seedDistribution = destruction::SeedDistribution::Clustered;
    config.clusterParams.clusterCount = 2;
    config.clusterParams.clusterRadius = 0.3f;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);
    CHECK(result.fragments.size() >= 2);
}

TEST_CASE("fracture: artist-placed seeds work") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 3;
    config.seedDistribution = destruction::SeedDistribution::ArtistPlaced;
    config.artistSeeds = {
        {-0.2f, 0.0f, 0.0f},
        { 0.2f, 0.0f, 0.0f},
        { 0.0f, 0.3f, 0.0f}
    };
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);

    CHECK(result.success);
    CHECK(result.fragments.size() >= 2);
}

// VK-1844: a cut is closed again, whatever the vertices of the mesh look like. The caps joined the cut edges by vertex
// index, which a hard-edged mesh does not share between its sides, so its pieces were hollow.
TEST_CASE("fracture: VK-1844: the pieces of a cube are solids that fill it") {
    const auto hard = destruction::VoronoiFracture::fracture(makeHardCube(), cells(8, 7));
    REQUIRE(makeHardCube().lodLevels[0].vertices.size() == 24);
    REQUIRE(hard.fragments.size() == 8);
    CHECK(checkSolids(hard) == doctest::Approx(8.0).epsilon(1e-5));

    // A vertex per corner: the same shape, so the same pieces.
    REQUIRE(makeWeldedCube().lodLevels[0].vertices.size() == 8);
    const auto welded = destruction::VoronoiFracture::fracture(makeWeldedCube(), cells(8, 7));
    REQUIRE(welded.fragments.size() == 8);
    for (size_t i = 0; i < 8; ++i)
    {
        CAPTURE(i);
        CHECK(openEdges(welded.fragments[i].mesh.lodLevels[0]).empty());
        CHECK(welded.fragments[i].volume == doctest::Approx(hard.fragments[i].volume).epsilon(1e-5));
        CHECK(glm::distance(welded.fragments[i].centerOfMass, hard.fragments[i].centerOfMass) < 1e-4f);
    }
}

TEST_CASE("fracture: VK-1844: a cell inside the mesh is a piece") {
    SUBCASE("one in the middle") {
        // Every plane between the middle seed and another is 0.5 away from the middle: a cube with sides of 1 m. The
        // planes between the other seeds run through the edges of the mesh, and part what is left into six.
        auto config = cells(7, 1);
        config.seedDistribution = destruction::SeedDistribution::ArtistPlaced;
        config.artistSeeds = {{0, 0, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        const auto result = destruction::VoronoiFracture::fracture(makeHardCube(), config);
        REQUIRE(result.fragments.size() == 7);
        CHECK(checkSolids(result) == doctest::Approx(8.0).epsilon(1e-5));

        const auto& middle = result.fragments[0];
        CHECK(middle.volume == doctest::Approx(1.0).epsilon(1e-5));
        CHECK(glm::length(middle.centerOfMass) < 1e-5f);
        const Box box = boxOf(middle.mesh.lodLevels[0]);
        CHECK(glm::distance(box.min, glm::vec3(-0.5f)) < 1e-5f);
        CHECK(glm::distance(box.max, glm::vec3(0.5f)) < 1e-5f);
        for (size_t i = 1; i < 7; ++i)
            CHECK(result.fragments[i].volume == doctest::Approx(7.0 / 6.0).epsilon(1e-5));
    }
    SUBCASE("as many pieces as cells") {
        const auto result = destruction::VoronoiFracture::fracture(makeHardCube(), cells(100, 42));
        CHECK(result.fragments.size() == 100);
        CHECK(checkSolids(result) == doctest::Approx(8.0).epsilon(1e-5));
        CHECK(std::ranges::any_of(result.fragments, [](const destruction::FragmentData& piece)
        {
            const Box box = boxOf(piece.mesh.lodLevels[0]);
            return glm::all(glm::greaterThan(box.min, glm::vec3(-0.99f))) &&
                glm::all(glm::lessThan(box.max, glm::vec3(0.99f)));
        }));
    }
}

TEST_CASE("fracture: VK-1844: notches, tunnels, cavities and separate parts stay what they are") {
    resource::LODLevel lod;
    double volume = 0.0;
    size_t pieces = 8;
    SUBCASE("an L") {
        const glm::vec2 outline[6] = {{0, 0}, {2, 0}, {2, 1}, {1, 1}, {1, 2}, {0, 2}};
        for (int i = 0; i < 6; ++i)
        {
            const glm::vec2 a = outline[i];
            const glm::vec2 b = outline[(i + 1) % 6];
            addQuad(lod, {a, 0}, {b, 0}, {b, 1}, {a, 1});
        }
        // Two quads from the outer corner to the notch, so their corners are those of the walls.
        for (const auto& quad : {std::array{outline[0], outline[1], outline[2], outline[3]},
                                 std::array{outline[0], outline[3], outline[4], outline[5]}})
        {
            addQuad(lod, {quad[0], 1}, {quad[1], 1}, {quad[2], 1}, {quad[3], 1});
            addQuad(lod, {quad[3], 0}, {quad[2], 0}, {quad[1], 0}, {quad[0], 0});
        }
        volume = 3.0;
    }
    SUBCASE("a square tube") {
        const glm::vec2 outer[4] = {{0, 0}, {3, 0}, {3, 3}, {0, 3}};
        const glm::vec2 inner[4] = {{1, 1}, {2, 1}, {2, 2}, {1, 2}};
        for (int i = 0; i < 4; ++i)
        {
            const int j = (i + 1) % 4;
            addQuad(lod, {outer[i], 0}, {outer[j], 0}, {outer[j], 2}, {outer[i], 2});
            addQuad(lod, {inner[j], 0}, {inner[i], 0}, {inner[i], 2}, {inner[j], 2});
            addQuad(lod, {outer[i], 2}, {outer[j], 2}, {inner[j], 2}, {inner[i], 2});
            addQuad(lod, {outer[j], 0}, {outer[i], 0}, {inner[i], 0}, {inner[j], 0});
        }
        volume = (9.0 - 1.0) * 2.0;
    }
    SUBCASE("a hollow box") {
        addBox(lod, glm::vec3(-1.0f), glm::vec3(1.0f));
        addBox(lod, glm::vec3(-0.5f), glm::vec3(0.5f), Side::In);
        volume = 8.0 - 1.0;
    }
    SUBCASE("two boxes") {
        addBox(lod, {-1, -1, -1}, {1, 1, 1});
        addBox(lod, {5, -1, -1}, {7, 1, 1});
        volume = 16.0;
        pieces = 6; // two of the eight cells lie in the gap
    }
    REQUIRE(openEdges(lod).empty());
    REQUIRE(volumeOf(lod) == doctest::Approx(volume));

    const auto result = destruction::VoronoiFracture::fracture(meshOf(std::move(lod)), cells(8, 7));
    CHECK(result.fragments.size() == pieces);
    CHECK(checkSolids(result) == doctest::Approx(volume).epsilon(1e-5));
}

TEST_CASE("fracture: VK-1844: two runs give the same bytes") {
    for (const auto& mesh : {makeHardCube(), makeWeldedCube()})
    {
        const auto first = destruction::VoronoiFracture::fracture(mesh, cells(27, 42));
        const auto second = destruction::VoronoiFracture::fracture(mesh, cells(27, 42));
        REQUIRE(first.fragments.size() == second.fragments.size());
        for (size_t i = 0; i < first.fragments.size(); ++i)
        {
            CAPTURE(i);
            const auto& a = first.fragments[i].mesh.lodLevels[0];
            const auto& b = second.fragments[i].mesh.lodLevels[0];
            CHECK(a.indices == b.indices);
            REQUIRE(a.vertices.size() == b.vertices.size());
            CHECK(std::memcmp(a.vertices.data(), b.vertices.data(), a.vertices.size() * sizeof(resource::Vertex)) == 0);
            CHECK(first.fragments[i].centerOfMass == second.fragments[i].centerOfMass);
            CHECK(first.fragments[i].volume == second.fragments[i].volume);
        }
    }
}

TEST_CASE("fracture: VK-1844: an open mesh stays open only where it was") {
    SUBCASE("a box without a lid") {
        resource::LODLevel lod;
        addBox(lod, glm::vec3(-1.0f), glm::vec3(1.0f), Side::Out, false);
        const auto result = destruction::VoronoiFracture::fracture(meshOf(std::move(lod)), cells(8, 7));
        REQUIRE(result.fragments.size() == 8);
        for (const auto& piece : result.fragments)
        {
            const auto& pieceLod = piece.mesh.lodLevels[0];
            CHECK(turnedTriangles(pieceLod) == 0);
            for (const auto& [from, to] : openEdges(pieceLod))
            {
                CHECK(from.y == doctest::Approx(1.0f));
                CHECK(to.y == doctest::Approx(1.0f));
            }
            const Box box = boxOf(pieceLod);
            CHECK(glm::all(glm::greaterThanEqual(piece.centerOfMass, box.min)));
            CHECK(glm::all(glm::lessThanEqual(piece.centerOfMass, box.max)));
        }
    }
    SUBCASE("a flat sheet has nothing to close") {
        resource::LODLevel lod;
        addQuad(lod, {-1, 0, 1}, {1, 0, 1}, {1, 0, -1}, {-1, 0, -1});
        const auto result = destruction::VoronoiFracture::fracture(meshOf(std::move(lod)), cells(8, 7));
        REQUIRE(result.success);
        float area = 0.0f;
        for (const auto& piece : result.fragments)
        {
            const auto& pieceLod = piece.mesh.lodLevels[0];
            for (size_t i = 0; i + 2 < pieceLod.indices.size(); i += 3)
            {
                const glm::vec3 a = pieceLod.vertices[pieceLod.indices[i]].position;
                area += glm::cross(pieceLod.vertices[pieceLod.indices[i + 1]].position - a,
                                   pieceLod.vertices[pieceLod.indices[i + 2]].position - a).y * 0.5f;
            }
            CHECK(piece.centerOfMass.y == doctest::Approx(0.0f));
            CHECK(std::ranges::all_of(pieceLod.vertices, [](const resource::Vertex& v) { return v.normal.y > 0.99f; }));
        }
        CHECK(area == doctest::Approx(4.0f).epsilon(1e-4));
    }
}

TEST_CASE("fracture: VK-1844: seeds in one place are one cell") {
    auto config = cells(3, 1);
    config.seedDistribution = destruction::SeedDistribution::ArtistPlaced;
    config.artistSeeds = {{0.5f, 0, 0}, {-0.5f, 0, 0}, {0.5f, 0, 0}};
    const auto result = destruction::VoronoiFracture::fracture(makeHardCube(), config);
    REQUIRE(result.fragments.size() == 2); // there were two of the right half
    CHECK(checkSolids(result) == doctest::Approx(8.0).epsilon(1e-5));
}

TEST_CASE("fracture: VK-1844: the size and the place of the mesh do not matter") {
    glm::vec3 centre(0.0f);
    float half = 1.0f;
    double tolerance = 1e-4;
    SUBCASE("a hundredth of a millimetre wide") { half = 5e-6f; }
    SUBCASE("a kilometre wide") { half = 500.0f; }
    SUBCASE("far from its origin") { centre = {1000.0f, 0.0f, -3000.0f}; tolerance = 1e-3; }
    resource::LODLevel lod;
    addBox(lod, centre - half, centre + half);
    const auto result = destruction::VoronoiFracture::fracture(meshOf(std::move(lod)), cells(8, 7));
    REQUIRE(result.fragments.size() == 8);
    double volume = 0.0;
    for (const auto& piece : result.fragments)
    {
        volume += piece.volume;
        const Box box = boxOf(piece.mesh.lodLevels[0]);
        CHECK(glm::all(glm::greaterThan(piece.centerOfMass, box.min)));
        CHECK(glm::all(glm::lessThan(piece.centerOfMass, box.max)));
    }
    const double expected = 8.0 * half * half * half;
    CHECK(volume / expected == doctest::Approx(1.0).epsilon(tolerance));
}

} // TEST_SUITE VoronoiFracture

// ============================================================
// toMeshesData tests
// ============================================================

TEST_SUITE("VoronoiFracture::toMeshesData") {

TEST_CASE("toMeshesData: converts FractureResult to MeshesData") {
    auto cube = makeUnitCube();

    destruction::FractureConfig config;
    config.cellCount = 3;
    config.randomSeed = 42;
    config.generateConvexHulls = false;

    auto result = destruction::VoronoiFracture::fracture(cube, config);
    CHECK(result.success);

    auto meshesData = destruction::VoronoiFracture::toMeshesData(result);

    CHECK(meshesData.numberOfMeshes == result.fragments.size());
    CHECK(meshesData.meshes.size() == result.fragments.size());
    CHECK(meshesData.headerFileType == resource::FileType::MESH);
    CHECK_FALSE(meshesData.hasSkinning);

    for (size_t i = 0; i < result.fragments.size(); ++i)
    {
        CHECK(meshesData.meshes[i].name == result.fragments[i].mesh.name);
        CHECK_FALSE(meshesData.meshes[i].lodLevels.empty());
    }
}

} // TEST_SUITE toMeshesData

// ============================================================
// FractureResult tests
// ============================================================

TEST_SUITE("FractureResult") {

TEST_CASE("getTotalVertexCount: returns sum across all fragments") {
    destruction::FractureResult result;
    result.success = true;

    destruction::FragmentData frag1;
    resource::LODLevel lod1;
    lod1.vertices.resize(10);
    frag1.mesh.lodLevels.push_back(lod1);

    destruction::FragmentData frag2;
    resource::LODLevel lod2;
    lod2.vertices.resize(15);
    frag2.mesh.lodLevels.push_back(lod2);

    result.fragments.push_back(frag1);
    result.fragments.push_back(frag2);

    CHECK(result.getTotalVertexCount() == 25);
}

TEST_CASE("getTotalIndexCount: returns sum across all fragments") {
    destruction::FractureResult result;
    result.success = true;

    destruction::FragmentData frag;
    resource::LODLevel lod;
    lod.indices.resize(36);
    frag.mesh.lodLevels.push_back(lod);

    result.fragments.push_back(frag);

    CHECK(result.getTotalIndexCount() == 36);
}

TEST_CASE("getTotalVertexCount: empty result returns 0") {
    destruction::FractureResult result;
    CHECK(result.getTotalVertexCount() == 0);
    CHECK(result.getTotalIndexCount() == 0);
}

} // TEST_SUITE FractureResult
