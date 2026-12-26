#include <doctest.h>

#include "test_fracture_import_fixture.hpp"

#include <controllers/Import.hpp>
#include <types/LegacyFractureSettings.hpp>
#include <config/Config.hpp>
#include <destruction/VoronoiFracture.hpp>
#include <resource/AssetTypes.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

// VK-1847: a mesh import's fracture and convex decomposition settings are importer-declared options, so
// the .vfmeta records them and a reimport replays them. The fractured mesh's own .vfmeta had GUID 0:
// AssetMetadataSerializer refused it, and the first AssetRef to the file replaced it without its
// fracture data.

namespace
{
    namespace fs = std::filesystem;
    using namespace fracture_fixture;

    // One 2 m cube, placed by two nodes: from -6 to -4 and from 9 to 11 along X.
    constexpr std::string_view twoCubesDae = R"dae(<?xml version="1.0"?><COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_geometries>
    <geometry id="Box" name="Box"><mesh>
      <source id="Box-positions">
        <float_array id="Box-positions-array" count="24">-1 -1 -1  1 -1 -1  1 1 -1  -1 1 -1  -1 -1 1  1 -1 1  1 1 1  -1 1 1</float_array>
        <technique_common><accessor source="#Box-positions-array" count="8" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="Box-normals">
        <float_array id="Box-normals-array" count="18">0 0 -1  0 0 1  0 -1 0  0 1 0  -1 0 0  1 0 0</float_array>
        <technique_common><accessor source="#Box-normals-array" count="6" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <vertices id="Box-vertices"><input semantic="POSITION" source="#Box-positions"/></vertices>
      <triangles count="12">
        <input semantic="VERTEX" source="#Box-vertices" offset="0"/>
        <input semantic="NORMAL" source="#Box-normals" offset="1"/>
        <p>0 0 3 0 2 0  0 0 2 0 1 0  4 1 5 1 6 1  4 1 6 1 7 1  0 2 1 2 5 2  0 2 5 2 4 2  3 3 7 3 6 3  3 3 6 3 2 3  0 4 4 4 7 4  0 4 7 4 3 4  1 5 2 5 6 5  1 5 6 5 5 5</p>
      </triangles>
    </mesh></geometry>
  </library_geometries>
  <library_visual_scenes><visual_scene id="Scene" name="Scene">
    <node id="Left" name="Left"><translate sid="location">-5 0 0</translate><instance_geometry url="#Box"/></node>
    <node id="Right" name="Right"><translate sid="location">10 0 0</translate><instance_geometry url="#Box"/></node>
  </visual_scene></library_visual_scenes>
  <scene><instance_visual_scene url="#Scene"/></scene>
</COLLADA>)dae";
}

TEST_SUITE("MeshFractureReimport")
{
    TEST_CASE("VK-1847: a reimport from the recorded options rebuilds the same fractured mesh")
    {
        const CubeProject project("VertexForge_VK1847_Reimport");
        const auto first = project.import(Options{{"generateFractureData", true},
                                                  {"fractureFragmentCount", int32_t{6}},
                                                  {"fractureRandomSeed", int32_t{7}},
                                                  {"fractureInnerUVScale", 2.5f}});
        REQUIRE(fs::exists(project.fractured()));

        // The import reports it, so the asset database registers it.
        const bool reported = std::ranges::any_of(first.fileResults, [&](const controllers::ImportFileResult& r)
        {
            return r.success && r.assetType == resource::AssetType::Mesh &&
                fs::path(r.outputPath).filename() == project.fractured().filename();
        });
        CHECK(reported);

        const auto before = project.meta("cube_fractured.vfMesh");
        REQUIRE(before.has_value()); // GUID 0 made load refuse it
        CHECK(before->guid.isValid());
        CHECK(before->importSourcePath == project.source.string());
        REQUIRE(before->fractureData.has_value());
        const auto& pieces = before->fractureData->fragments;
        REQUIRE(pieces.size() >= 2);
        const uint32_t submeshes = meshCount(project.fractured());
        // VK-1868: the header counted fragments that were then skipped.
        CHECK(submeshes == pieces.size());
        CHECK(submeshes == before->fractureData->fragmentCount);

        const Options recorded = project.recorded();
        CHECK(std::get<bool>(recorded.at("generateFractureData")));
        CHECK(intOf(recorded, "fractureFragmentCount") == 6);
        CHECK(intOf(recorded, "fractureRandomSeed") == 7);
        CHECK(std::get<float>(recorded.at("fractureInnerUVScale")) == doctest::Approx(2.5f));

        // Only the mesh file goes: its .vfmeta is what keeps the GUID, as when the file is overwritten.
        fs::remove(project.fractured());
        project.import(recorded);
        REQUIRE(fs::exists(project.fractured()));
        CHECK(meshCount(project.fractured()) == submeshes);

        const auto after = project.meta("cube_fractured.vfMesh");
        REQUIRE(after.has_value());
        CHECK(after->guid == before->guid);
        REQUIRE(after->fractureData.has_value());
        REQUIRE(after->fractureData->fragments.size() == pieces.size());
        for (size_t i = 0; i < pieces.size(); ++i)
        {
            CAPTURE(i);
            CHECK(after->fractureData->fragments[i].centerOfMass.x == doctest::Approx(pieces[i].centerOfMass.x));
            CHECK(after->fractureData->fragments[i].centerOfMass.y == doctest::Approx(pieces[i].centerOfMass.y));
            CHECK(after->fractureData->fragments[i].centerOfMass.z == doctest::Approx(pieces[i].centerOfMass.z));
        }
    }

    TEST_CASE("VK-1868: a fragment needs three vertices and three indices")
    {
        resource::MeshData mesh;
        CHECK_FALSE(destruction::VoronoiFracture::hasUsableGeometry(mesh));

        mesh.lodLevels.resize(1);
        mesh.lodLevels[0].indices = {0, 1, 0};
        mesh.lodLevels[0].vertices.resize(2); // passed the old filter, and was then skipped by the writer
        CHECK_FALSE(destruction::VoronoiFracture::hasUsableGeometry(mesh));

        mesh.lodLevels[0].vertices.resize(3);
        CHECK(destruction::VoronoiFracture::hasUsableGeometry(mesh));

        mesh.lodLevels[0].indices.resize(2);
        CHECK_FALSE(destruction::VoronoiFracture::hasUsableGeometry(mesh));
    }

    TEST_CASE("VK-1844: the pieces of a combined mesh are those of the whole mesh, where its nodes put it")
    {
        const CubeProject project("VertexForge_VK1844_Combined", twoCubesDae, "cube.dae");
        const auto result = project.import(Options{{"combineMeshes", true},
                                                   {"generateFractureData", true},
                                                   {"fractureFragmentCount", int32_t{8}},
                                                   {"fractureRandomSeed", int32_t{7}}});
        CHECK(result.failureCount == 0);
        REQUIRE(fs::exists(project.fractured()));
        checkBounds(boundsOf(project.mesh()), {-6.0f, -1.0f, -1.0f}, {11.0f, 1.0f, 1.0f});
        // They were those of the first mesh in its own coordinates: one cube around the origin.
        checkBounds(boundsOfPieces(project), {-6.0f, -1.0f, -1.0f}, {11.0f, 1.0f, 1.0f});
    }

    TEST_CASE("VK-1847: a default import records fracture as off and writes no fractured mesh")
    {
        const CubeProject project("VertexForge_VK1847_Default");
        project.import(Options{});
        CHECK_FALSE(fs::exists(project.fractured()));

        const Options recorded = project.recorded();
        const auto descs = controllers::Import::optionsForExtension("obj");
        for (const auto& desc : descs)
        {
            // The four older options are recorded only when the caller sets them.
            if (desc.key.starts_with("vhacd") || desc.key.starts_with("fracture") || desc.key.starts_with("generate"))
            {
                CAPTURE(desc.key);
                REQUIRE(recorded.contains(desc.key));
                CHECK(recorded.at(desc.key) == desc.defaultValue);
            }
        }
    }

    TEST_CASE("VK-1847: every setting round-trips, clamped to its range")
    {
        const CubeProject project("VertexForge_VK1847_RoundTrip");
        const auto clustered = static_cast<int32_t>(importConfig::FractureSeedDistribution::Clustered);
        const auto custom = static_cast<int32_t>(importConfig::VHACDPreset::Custom);

        importConfig::ImportConfig config;
        // A caller that fills the struct (no option set) is recorded too; the seed uses all 32 bits.
        config.meshConfig.fractureConfig.randomSeed = 4000000000u;
        config.customOptions = {{"vhacdPreset", custom},
                                {"vhacdMaxHulls", int32_t{1000}},
                                {"vhacdMaxVerticesPerHull", std::string("wrong type")},
                                {"vhacdMinVolumeError", int32_t{2}},
                                {"fractureSeedDistribution", clustered},
                                {"fractureClusterCount", int32_t{-5}},
                                {"fractureClusterRadius", 0.5f}};
        project.import(config);

        const Options recorded = project.recorded();
        CHECK(intOf(recorded, "vhacdPreset") == custom);
        CHECK(intOf(recorded, "vhacdMaxHulls") == 64);
        CHECK(intOf(recorded, "vhacdMaxVerticesPerHull") == 64); // the default
        CHECK(std::get<float>(recorded.at("vhacdMinVolumeError")) == doctest::Approx(2.0f));
        CHECK(intOf(recorded, "fractureSeedDistribution") == clustered);
        CHECK(intOf(recorded, "fractureClusterCount") == 1);
        CHECK(std::get<float>(recorded.at("fractureClusterRadius")) == doctest::Approx(0.5f));
        CHECK(static_cast<uint32_t>(intOf(recorded, "fractureRandomSeed")) == 4000000000u);
    }

    TEST_CASE("VK-1847: a mesh from before the settings were recorded is recognised")
    {
        const CubeProject project("VertexForge_VK1847_Legacy");
        const fs::path mesh = project.dir / "cube.vfMesh";
        CHECK(types::legacyFractureOptions(mesh, {}).empty()); // no fractured version

        std::ofstream(project.fractured(), std::ios::binary) << "mesh";
        const Options bare = types::legacyFractureOptions(mesh, {});
        REQUIRE(bare.size() == 1); // its .vfmeta is gone or lost the data
        CHECK(std::get<bool>(bare.at("generateFractureData")));

        std::ofstream(project.fractured().string() + ".vfmeta", std::ios::binary)
            << R"({"guid":"0","fractureData":{"fragmentCount":9,"seedDistribution":1,)"
            << R"("randomSeed":4000000000,"innerUVScale":2.0}})";
        const Options guessed = types::legacyFractureOptions(mesh, {});
        CHECK(intOf(guessed, "fractureFragmentCount") == 9);
        CHECK(intOf(guessed, "fractureSeedDistribution") == 1);
        CHECK(static_cast<uint32_t>(intOf(guessed, "fractureRandomSeed")) == 4000000000u);
        CHECK(std::get<float>(guessed.at("fractureInnerUVScale")) == doctest::Approx(2.0f));

        // Recorded settings, even "off", are never second-guessed.
        CHECK(types::legacyFractureOptions(mesh, Options{{"generateFractureData", false}}).empty());
    }
}
