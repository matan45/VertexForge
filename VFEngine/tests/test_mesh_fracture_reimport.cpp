#include <doctest.h>

#include <controllers/Import.hpp>
#include <registry/builtin/BuiltinImporters.hpp>
#include <types/LegacyFractureSettings.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <config/Config.hpp>
#include <destruction/VoronoiFracture.hpp>
#include <resource/AssetTypes.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

// VK-1847: a mesh import's fracture and convex decomposition settings are importer-declared options, so
// the .vfmeta records them and a reimport replays them. The fractured mesh's own .vfmeta had GUID 0:
// AssetMetadataSerializer refused it, and the first AssetRef to the file replaced it without its
// fracture data.

namespace
{
    namespace fs = std::filesystem;
    using Options = std::map<std::string, importConfig::ImportOptionValue>;

    constexpr const char* cubeObj =
        "o Cube\n"
        "v -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\n"
        "v -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n"
        "vt 0 0\n"
        "vn 0 0 -1\nvn 0 0 1\nvn 0 -1 0\nvn 0 1 0\nvn -1 0 0\nvn 1 0 0\n"
        "f 1/1/1 4/1/1 3/1/1 2/1/1\n"
        "f 5/1/2 6/1/2 7/1/2 8/1/2\n"
        "f 1/1/3 2/1/3 6/1/3 5/1/3\n"
        "f 4/1/4 8/1/4 7/1/4 3/1/4\n"
        "f 1/1/5 5/1/5 8/1/5 4/1/5\n"
        "f 2/1/6 3/1/6 7/1/6 6/1/6\n";

    struct CubeProject
    {
        fs::path dir;
        fs::path source;

        explicit CubeProject(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            source = dir / "cube.obj";
            std::ofstream(source, std::ios::binary) << cubeObj;
        }
        ~CubeProject()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        CubeProject(const CubeProject&) = delete;
        CubeProject& operator=(const CubeProject&) = delete;

        controllers::ImportResult import(const importConfig::ImportConfig& config) const
        {
            import::builtin::ensureRegistered();
            controllers::Import::setLocation(dir.string());
            return controllers::Import::importFiles({importConfig::ImportFiles(source.string(), config)});
        }

        controllers::ImportResult import(const Options& options) const
        {
            importConfig::ImportConfig config;
            config.customOptions = options;
            return import(config);
        }

        fs::path fractured() const { return dir / "cube_fractured.vfMesh"; }

        std::optional<asset::AssetMetadata> meta(const char* asset) const
        {
            return asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(dir / asset));
        }

        // What a plain Reimport replays.
        Options recorded() const
        {
            const auto metadata = meta("cube.vfMesh");
            REQUIRE(metadata.has_value());
            return metadata->importOptions;
        }
    };

    // The uint32 numMeshes field of the .vfMesh header (offset 13, see writeFileHeader in Mesh.cpp).
    uint32_t meshCount(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in.good());
        in.seekg(13, std::ios::beg);
        unsigned char b[4] = {};
        in.read(reinterpret_cast<char*>(b), 4);
        REQUIRE(in.gcount() == 4);
        return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
               (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    }

    int32_t intOf(const Options& options, const char* key) { return std::get<int32_t>(options.at(key)); }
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
