#include <doctest.h>

#include "test_fracture_import_fixture.hpp"

#include <controllers/Import.hpp>
#include <resource/AssetTypes.hpp>

#include <cstdint>
#include <filesystem>
#include <future>
#include <optional>
#include <string>
#include <string_view>

// VK-1844: Import::fractureMesh breaks a mesh that is imported already, without its source file: the pieces an import
// with "Generate Fracture Data" makes, in the same place, with the same .vfmeta.

namespace
{
    namespace fs = std::filesystem;
    using namespace fracture_fixture;

    controllers::ImportResult fracture(const CubeProject& project, const Options& options,
                                       threading::CancellationToken::Ptr cancelToken = nullptr)
    {
        return controllers::Import::fractureMesh(project.mesh().string(), options, nullptr, std::move(cancelToken));
    }

    // The error of a run that must fail and change nothing.
    std::string failure(const CubeProject& project, const fs::path& mesh)
    {
        const auto before = project.snapshot();
        const auto result = controllers::Import::fractureMesh(mesh.string(), {});
        CHECK(result.successCount == 0);
        CHECK(result.failureCount == 1);
        CHECK(result.cancelledCount == 0);
        CHECK((project.snapshot() == before));
        REQUIRE(result.fileResults.size() == 1);
        CHECK_FALSE(result.fileResults[0].success);
        return result.fileResults[0].errorMessage;
    }

    // cubeObj again, 6 m along X and with a material of its own, so that a combined import writes two submeshes.
    constexpr std::string_view secondCube =
        "o Second\n"
        "v 5 -1 -1\nv 7 -1 -1\nv 7 1 -1\nv 5 1 -1\n"
        "v 5 -1 1\nv 7 -1 1\nv 7 1 1\nv 5 1 1\n"
        "usemtl Blue\n"
        "f 9/1/1 12/1/1 11/1/1 10/1/1\n"
        "f 13/1/2 14/1/2 15/1/2 16/1/2\n"
        "f 9/1/3 10/1/3 14/1/3 13/1/3\n"
        "f 12/1/4 16/1/4 15/1/4 11/1/4\n"
        "f 9/1/5 13/1/5 16/1/5 12/1/5\n"
        "f 10/1/6 11/1/6 15/1/6 14/1/6\n";

    // How far the vertex that lies farthest outside of the hull is from it, 0 when the hull holds them all.
    float farthestOutside(const resource::ConvexHull& hull, const std::vector<resource::Vertex>& vertices)
    {
        glm::vec3 inside(0.0f);
        for (const glm::vec3& corner : hull.vertices)
            inside += corner / static_cast<float>(hull.vertices.size());

        float farthest = 0.0f;
        for (size_t i = 0; i + 2 < hull.indices.size(); i += 3)
        {
            const glm::vec3 corner = hull.vertices.at(hull.indices[i]);
            glm::vec3 normal = glm::cross(hull.vertices.at(hull.indices[i + 1]) - corner,
                                          hull.vertices.at(hull.indices[i + 2]) - corner);
            if (glm::length(normal) < 1e-8f)
                continue;
            normal = glm::normalize(normal);
            if (glm::dot(normal, inside - corner) > 0.0f)
                normal = -normal;
            for (const resource::Vertex& vertex : vertices)
                farthest = std::max(farthest, glm::dot(normal, vertex.position - corner));
        }
        return farthest;
    }
}

TEST_SUITE("MeshFracturer")
{
    TEST_CASE("VK-1844: an imported mesh is broken into pieces, the same ones every time")
    {
        const CubeProject project("VertexForge_VK1844_Pieces");
        project.import(Options{});
        REQUIRE(fs::exists(project.mesh()));
        REQUIRE_FALSE(fs::exists(project.fractured()));
        const std::string source = project.snapshot().at("cube.vfMesh");
        const auto sourceMeta = project.meta("cube.vfMesh");
        REQUIRE(sourceMeta.has_value());

        // Without collision hulls: this is about the geometry, and V-HACD is slow.
        const Options options{{"fractureFragmentCount", int32_t{8}},
                              {"fractureRandomSeed", int32_t{7}},
                              {"fractureConvexHulls", false}};
        const auto result = fracture(project, options);
        CHECK(result.successCount == 1);
        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);
        CHECK(result.fileResults[0].success);
        CHECK(result.fileResults[0].assetType == resource::AssetType::Mesh);
        CHECK(result.fileResults[0].sourcePath == project.mesh().string());
        CHECK(fs::path(result.fileResults[0].outputPath) == project.fractured());

        const auto pieces = project.meta("cube_fractured.vfMesh");
        REQUIRE(pieces.has_value());
        CHECK(pieces->guid.isValid());
        CHECK(pieces->type == resource::AssetType::Mesh);
        REQUIRE(pieces->fractureData.has_value());
        CHECK(pieces->fractureData->randomSeed == 7);
        CHECK(pieces->fractureData->fragmentCount >= 2);
        CHECK(pieces->fractureData->fragmentCount <= 8);
        CHECK(pieces->fractureData->fragments.size() == pieces->fractureData->fragmentCount);
        CHECK(meshCount(project.fractured()) == pieces->fractureData->fragmentCount);
        checkBounds(boundsOfPieces(project), glm::vec3(-1.0f), glm::vec3(1.0f));

        // The mesh itself is only read.
        const auto first = project.snapshot();
        CHECK((first.at("cube.vfMesh") == source));
        const auto sourceMetaAfter = project.meta("cube.vfMesh");
        REQUIRE(sourceMetaAfter.has_value());
        CHECK(sourceMetaAfter->guid == sourceMeta->guid);

        CHECK(fracture(project, options).successCount == 1);
        CHECK((project.snapshot() == first)); // the .vfmeta files too: every reference keeps its GUID
    }

    TEST_CASE("VK-1844: the settings are recorded, so a Reimport rebuilds the pieces")
    {
        const CubeProject project("VertexForge_VK1844_Recorded");
        project.import(Options{});
        CHECK(fracture(project, Options{{"fractureFragmentCount", int32_t{6}},
                                        {"fractureRandomSeed", int32_t{7}},
                                        {"fractureInnerUVScale", 2.5f},
                                        {"fractureConvexHulls", false},
                                        {"combineMeshes", true}}) // not a fracture setting: ignored
                  .successCount == 1);
        const auto before = project.meta("cube_fractured.vfMesh");
        REQUIRE(before.has_value());
        REQUIRE(before->fractureData.has_value());

        const Options recorded = project.recorded();
        for (const auto& desc : controllers::Import::optionsForExtension("obj"))
        {
            if (!desc.key.starts_with("fracture"))
                continue;
            CAPTURE(desc.key);
            REQUIRE(recorded.contains(desc.key));
            if (desc.key != "fractureFragmentCount" && desc.key != "fractureRandomSeed" &&
                desc.key != "fractureInnerUVScale" && desc.key != "fractureConvexHulls")
            {
                CHECK(recorded.at(desc.key) == desc.defaultValue);
            }
        }
        CHECK(std::get<bool>(recorded.at("generateFractureData")));
        CHECK(intOf(recorded, "fractureFragmentCount") == 6);
        CHECK(intOf(recorded, "fractureRandomSeed") == 7);
        CHECK(std::get<float>(recorded.at("fractureInnerUVScale")) == doctest::Approx(2.5f));
        CHECK_FALSE(std::get<bool>(recorded.at("fractureConvexHulls")));
        CHECK_FALSE((recorded.contains("combineMeshes") && std::get<bool>(recorded.at("combineMeshes"))));

        project.import(recorded);
        const auto after = project.meta("cube_fractured.vfMesh");
        REQUIRE(after.has_value());
        CHECK(after->guid == before->guid);
        REQUIRE(after->fractureData.has_value());
        REQUIRE(after->fractureData->fragments.size() == before->fractureData->fragments.size());
        CHECK(meshCount(project.fractured()) == before->fractureData->fragmentCount);
        for (size_t i = 0; i < after->fractureData->fragments.size(); ++i)
        {
            CAPTURE(i);
            const auto& piece = after->fractureData->fragments[i];
            const auto& same = before->fractureData->fragments[i];
            for (int axis = 0; axis < 3; ++axis)
            {
                CHECK(piece.bboxMin[axis] == doctest::Approx(same.bboxMin[axis]).epsilon(0.001));
                CHECK(piece.bboxMax[axis] == doctest::Approx(same.bboxMax[axis]).epsilon(0.001));
            }
        }
    }

    TEST_CASE("VK-1844: every submesh of the mesh is broken")
    {
        const CubeProject project("VertexForge_VK1844_Submeshes",
                                  "mtllib cube.mtl\nusemtl Red\n" + std::string(import_fixture::cubeObj) +
                                      std::string(secondCube));
        project.put("cube.mtl", "newmtl Red\nKd 1 0 0\nnewmtl Blue\nKd 0 0 1\n");
        project.import(Options{{"combineMeshes", true}});
        REQUIRE(meshCount(project.mesh()) == 2);

        CHECK(fracture(project, Options{{"fractureFragmentCount", int32_t{8}},
                                        {"fractureRandomSeed", int32_t{7}},
                                        {"fractureConvexHulls", false}})
                  .successCount == 1);
        checkBounds(boundsOf(project.mesh()), {-1.0f, -1.0f, -1.0f}, {7.0f, 1.0f, 1.0f});
        checkBounds(boundsOfPieces(project), {-1.0f, -1.0f, -1.0f}, {7.0f, 1.0f, 1.0f});
    }

    TEST_CASE("The collision hull of a slanted piece holds the whole piece")
    {
        const CubeProject project("VertexForge_FractureHulls");
        project.import(Options{});
        REQUIRE(fracture(project, Options{{"fractureFragmentCount", int32_t{6}}, {"fractureRandomSeed", int32_t{7}}})
                    .successCount == 1);

        const auto stream = resource::MeshStreamResource::openStream(project.fractured().string());
        REQUIRE(stream != nullptr);
        REQUIRE(stream->getHeader().numSubmeshes >= 2);
        for (uint32_t piece = 0; piece < stream->getHeader().numSubmeshes; ++piece)
        {
            CAPTURE(piece);
            std::vector<resource::Vertex> vertices;
            std::vector<uint32_t> indices;
            REQUIRE(stream->readLODLevel(piece, 0, vertices, indices));
            resource::ConvexDecompositionData collision;
            REQUIRE(stream->readConvexDecomposition(piece, collision));
            REQUIRE(collision.hulls.size() == 1);
            REQUIRE(collision.hulls[0].indices.size() >= 12);

            // 32 corners cannot follow every edge: 0.085 is the farthest of these pieces of a cube of size 2.
            CHECK(farthestOutside(collision.hulls[0], vertices) < 0.1f);
        }
    }

    TEST_CASE("VK-1844: a cancelled fracture changes nothing")
    {
        const CubeProject project("VertexForge_VK1844_Cancelled");
        project.import(Options{});
        const auto before = project.snapshot();

        const auto token = controllers::Import::createCancelToken();
        token->cancel();
        const auto result = fracture(project, Options{}, token);
        CHECK(result.successCount == 0);
        CHECK(result.failureCount == 0);
        CHECK(result.cancelledCount == 1);
        REQUIRE(result.fileResults.size() == 1);
        CHECK(result.fileResults[0].cancelled);
        CHECK((project.snapshot() == before));
    }

    // Two agents, or an agent and a Reimport. Each run swaps the mesh first and writes the .vfmeta files after it.
    TEST_CASE("VK-1844: two runs at once leave the pieces, the centres and the settings of one of them")
    {
        const CubeProject project("VertexForge_VK1844_Parallel");
        project.import(Options{});
        const auto run = [&project](int32_t pieces)
        {
            return fracture(project, Options{{"fractureFragmentCount", pieces},
                                             {"fractureRandomSeed", int32_t{7}},
                                             {"fractureConvexHulls", false}});
        };

        std::optional<asset::AssetGUID> guid;
        for (int round = 0; round < 8; ++round)
        {
            CAPTURE(round);
            auto few = std::async(std::launch::async, run, 3);
            auto many = std::async(std::launch::async, run, 12);
            CHECK(few.get().successCount == 1);
            CHECK(many.get().successCount == 1);

            const auto pieces = project.meta("cube_fractured.vfMesh");
            REQUIRE(pieces.has_value());
            REQUIRE(pieces->fractureData.has_value());
            const uint32_t count = meshCount(project.fractured());
            CHECK(pieces->fractureData->fragmentCount == count);
            checkBounds(boundsOfPieces(project), glm::vec3(-1.0f), glm::vec3(1.0f));
            CHECK(intOf(project.recorded(), "fractureFragmentCount") == (count <= 3 ? 3 : 12));

            CHECK(pieces->guid == guid.value_or(pieces->guid));
            guid = pieces->guid;
        }
    }

    TEST_CASE("VK-1844: a piece count outside the importer's range is clamped")
    {
        const CubeProject project("VertexForge_VK1844_Clamped");
        project.import(Options{});
        CHECK(fracture(project, Options{{"fractureFragmentCount", int32_t{1000}}, {"fractureConvexHulls", false}})
                  .successCount == 1);
        CHECK(intOf(project.recorded(), "fractureFragmentCount") == 100);
        CHECK(meshCount(project.fractured()) > 8);
        CHECK(meshCount(project.fractured()) <= 100);
    }

    TEST_CASE("VK-1844: a mesh that cannot be broken says why")
    {
        SUBCASE("the pieces themselves")
        {
            const CubeProject project("VertexForge_VK1844_Fractured");
            project.import(Options{});
            REQUIRE(fracture(project, Options{{"fractureFragmentCount", int32_t{4}}, {"fractureConvexHulls", false}})
                        .successCount == 1);
            CHECK(failure(project, project.fractured()).find("is a fractured mesh itself") != std::string::npos);
        }
        SUBCASE("a file that is not there")
        {
            const CubeProject project("VertexForge_VK1844_Missing");
            CHECK(failure(project, project.dir / "gone.vfMesh").find("cannot read") != std::string::npos);
        }
        SUBCASE("too little geometry")
        {
            const CubeProject project("VertexForge_VK1844_Triangle", import_fixture::triangleObj);
            project.import(Options{});
            REQUIRE(fs::exists(project.mesh()));
            CHECK(failure(project, project.mesh()) == "the mesh has fewer than 4 triangles");
        }
        SUBCASE("another mesh has the name of the pieces")
        {
            const CubeProject project("VertexForge_VK1844_Taken");
            project.put("cube_fractured.obj", import_fixture::quadObj);
            CHECK(project.ImportFolder::import({"cube.obj", "cube_fractured.obj"}).failureCount == 0);
            REQUIRE(fs::exists(project.fractured()));
            CHECK(failure(project, project.mesh()).find("is an asset of its own") != std::string::npos);
        }
    }
}
