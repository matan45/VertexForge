#include <doctest.h>
#include <resource/ConvexDecompositionSidecar.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/Types.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
    std::filesystem::path uniqueMeshPath()
    {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        return std::filesystem::temp_directory_path()
            / ("vf_convex_sidecar_" + std::to_string(ticks) + ".vfMesh");
    }

    resource::ConvexDecompositionData makeConvexData(float x, bool shrinkWrap)
    {
        resource::ConvexDecompositionData data;
        data.hasDecomposition = true;
        data.params.maxConvexHulls = 4;
        data.params.resolution = 12345;
        data.params.maxVerticesPerHull = 32;
        data.params.minVolumePercentError = 2.5f;
        data.params.maxRecursionDepth = 7;
        data.params.shrinkWrap = shrinkWrap;

        resource::ConvexHull hull;
        hull.vertices = {
            {x, 0.0f, 0.0f},
            {x + 1.0f, 0.0f, 0.0f},
            {x, 1.0f, 0.0f}
        };
        hull.indices = {0, 1, 2};
        hull.center = {x + 0.33f, 0.33f, 0.0f};
        hull.volume = 0.5f;
        data.hulls.push_back(std::move(hull));
        return data;
    }

    void cleanupSidecar(const std::filesystem::path& meshPath)
    {
        std::error_code ec;
        std::filesystem::remove(resource::ConvexDecompositionSidecar::sidecarPathForMesh(meshPath.string()), ec);
        std::filesystem::remove(resource::ConvexDecompositionSidecar::sidecarPathForMesh(meshPath.string()).string() + ".tmp", ec);
        std::filesystem::remove(resource::ConvexDecompositionSidecar::sidecarPathForMesh(meshPath.string()).string() + ".bak", ec);
    }
}

TEST_SUITE("ConvexDecompositionSidecar")
{
    TEST_CASE("save and load preserves convex decomposition params and hulls")
    {
        const auto meshPath = uniqueMeshPath();
        cleanupSidecar(meshPath);

        resource::ConvexDecompositionSidecarEntry entry;
        entry.submeshIndex = 2;
        entry.data = makeConvexData(3.0f, false);
        entry.geometryHash = 0x0123456789ABCDEFull;

        REQUIRE(resource::ConvexDecompositionSidecar::save(meshPath.string(), {entry}));

        std::vector<resource::ConvexDecompositionSidecarEntry> entries;
        REQUIRE(resource::ConvexDecompositionSidecar::load(meshPath.string(), entries));
        REQUIRE(entries.size() == 1);
        CHECK(entries[0].submeshIndex == 2);
        CHECK(entries[0].geometryHash == 0x0123456789ABCDEFull);
        const resource::ConvexDecompositionData& loaded = entries[0].data;
        CHECK(loaded.isValid());
        CHECK(loaded.params.resolution == 12345);
        CHECK(loaded.params.shrinkWrap == false);
        REQUIRE(loaded.hulls.size() == 1);
        REQUIRE(loaded.hulls[0].vertices.size() == 3);
        CHECK(loaded.hulls[0].vertices[0].x == doctest::Approx(3.0f));

        cleanupSidecar(meshPath);
    }

    TEST_CASE("upsert replaces one submesh while preserving others")
    {
        const auto meshPath = uniqueMeshPath();
        cleanupSidecar(meshPath);

        resource::ConvexDecompositionSidecarEntry entry0{0, makeConvexData(0.0f, true)};
        resource::ConvexDecompositionSidecarEntry entry1{1, makeConvexData(10.0f, true)};
        REQUIRE(resource::ConvexDecompositionSidecar::save(meshPath.string(), {entry0, entry1}));

        resource::ConvexDecompositionSidecarEntry replacement{1, makeConvexData(20.0f, false)};
        REQUIRE(resource::ConvexDecompositionSidecar::upsert(meshPath.string(), {replacement}));

        std::vector<resource::ConvexDecompositionSidecarEntry> loaded;
        REQUIRE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        REQUIRE(loaded.size() == 2);
        CHECK(loaded[0].submeshIndex == 0);
        CHECK(loaded[1].submeshIndex == 1);
        CHECK(loaded[0].data.hulls[0].vertices[0].x == doctest::Approx(0.0f));
        CHECK(loaded[1].data.hulls[0].vertices[0].x == doctest::Approx(20.0f));
        CHECK(loaded[1].data.params.shrinkWrap == false);

        cleanupSidecar(meshPath);
    }

    TEST_CASE("VK-1902: upsert drops the entries of submeshes the mesh no longer has")
    {
        const auto meshPath = uniqueMeshPath();
        cleanupSidecar(meshPath);
        REQUIRE(resource::ConvexDecompositionSidecar::save(
            meshPath.string(), {{0, makeConvexData(0.0f, true)}, {3, makeConvexData(3.0f, true)}}));

        REQUIRE(resource::ConvexDecompositionSidecar::upsert(meshPath.string(), {{1, makeConvexData(1.0f, true)}}, 2));

        std::vector<resource::ConvexDecompositionSidecarEntry> loaded;
        REQUIRE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        REQUIRE(loaded.size() == 2);
        CHECK(loaded[0].submeshIndex == 0);
        CHECK(loaded[1].submeshIndex == 1);

        cleanupSidecar(meshPath);
    }

    TEST_CASE("VK-1976: a sidecar saved before the hash existed is refused")
    {
        const auto meshPath = uniqueMeshPath();
        cleanupSidecar(meshPath);
        {
            using resource::endian::writeLE;
            std::ofstream file(resource::ConvexDecompositionSidecar::sidecarPathForMesh(meshPath.string()),
                               std::ios::binary);
            writeLE<uint32_t>(file, 0x58434656u); // 'VFCX'
            writeLE<uint32_t>(file, 1u);          // version 1
            writeLE<uint32_t>(file, 1u);          // one entry
            writeLE<uint32_t>(file, 5u);          // submesh, followed by its hulls at once
            writeLE<uint8_t>(file, 1);
            writeLE<uint32_t>(file, 4u);     // maxConvexHulls
            writeLE<uint32_t>(file, 12345u); // resolution
            writeLE<uint32_t>(file, 32u);    // maxVerticesPerHull
            writeLE<float>(file, 2.5f);      // minVolumePercentError
            writeLE<uint32_t>(file, 7u);     // maxRecursionDepth
            writeLE<uint8_t>(file, 1);       // shrinkWrap
            writeLE<uint32_t>(file, 1u);     // one hull
            writeLE<uint32_t>(file, 1u);     // one vertex
            for (const float value : {6.0f, 7.0f, 8.0f})
                writeLE<float>(file, value);
            writeLE<uint32_t>(file, 0u); // no indices
            for (const float value : {6.0f, 7.0f, 8.0f, 0.5f})
                writeLE<float>(file, value); // centre, volume
        }

        std::vector<resource::ConvexDecompositionSidecarEntry> loaded;
        CHECK_FALSE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        CHECK(loaded.empty());

        // Regenerate Convex Decomposition replaces it.
        REQUIRE(resource::ConvexDecompositionSidecar::upsert(meshPath.string(), {{0, makeConvexData(0.0f, true)}}));
        REQUIRE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        REQUIRE(loaded.size() == 1);
        CHECK(loaded[0].submeshIndex == 0);

        cleanupSidecar(meshPath);
    }

    TEST_CASE("a truncated sidecar gives nothing, and upsert does not save its remains")
    {
        const auto meshPath = uniqueMeshPath();
        cleanupSidecar(meshPath);
        REQUIRE(resource::ConvexDecompositionSidecar::save(
            meshPath.string(), {{0, makeConvexData(0.0f, true)}, {1, makeConvexData(1.0f, true)}}));
        const auto sidecar = resource::ConvexDecompositionSidecar::sidecarPathForMesh(meshPath.string());
        std::filesystem::resize_file(sidecar, std::filesystem::file_size(sidecar) - 40);

        std::vector<resource::ConvexDecompositionSidecarEntry> loaded;
        CHECK_FALSE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        CHECK(loaded.empty());

        REQUIRE(resource::ConvexDecompositionSidecar::upsert(meshPath.string(), {{2, makeConvexData(2.0f, true)}}));
        REQUIRE(resource::ConvexDecompositionSidecar::load(meshPath.string(), loaded));
        REQUIRE(loaded.size() == 1);
        CHECK(loaded[0].submeshIndex == 2);

        cleanupSidecar(meshPath);
    }

    TEST_CASE("VK-1902: the geometry hash follows what hulls are made from, and nothing else")
    {
        using Sidecar = resource::ConvexDecompositionSidecar;
        std::vector<resource::Vertex> vertices(4);
        for (size_t i = 0; i < vertices.size(); ++i)
        {
            vertices[i].position = glm::vec3(static_cast<float>(i), static_cast<float>(i * i), 1.0f);
            vertices[i].normal = glm::vec3(0.0f, 1.0f, 0.0f);
            vertices[i].texCoords = glm::vec2(0.0f);
        }
        const std::vector<uint32_t> indices{0, 1, 2, 0, 2, 3};
        const uint64_t hash = Sidecar::geometryHash(vertices, indices);
        CHECK(hash != 0);
        CHECK(Sidecar::geometryHash(vertices, indices) == hash);
        CHECK(Sidecar::geometryHash({}, {}) != 0);

        SUBCASE("a moved vertex")
        {
            vertices[2].position.y += 0.001f;
            CHECK(Sidecar::geometryHash(vertices, indices) != hash);
        }
        SUBCASE("another triangle")
        {
            CHECK(Sidecar::geometryHash(vertices, {0, 1, 2, 1, 2, 3}) != hash);
        }
        SUBCASE("one triangle less")
        {
            CHECK(Sidecar::geometryHash(vertices, {0, 1, 2}) != hash);
        }
        SUBCASE("one vertex more")
        {
            vertices.push_back(vertices.back());
            CHECK(Sidecar::geometryHash(vertices, indices) != hash);
        }
        SUBCASE("normals, UVs and skinning")
        {
            vertices[1].normal = glm::vec3(1.0f, 0.0f, 0.0f);
            vertices[1].texCoords = glm::vec2(0.5f);
            vertices[1].boneIndices = glm::ivec4(3, -1, -1, -1);
            vertices[1].boneWeights = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
            CHECK(Sidecar::geometryHash(vertices, indices) == hash);
        }
    }
}
