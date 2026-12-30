#include "test_import_fixture.hpp"

#include <asset/AssetMetadataSerializer.hpp>
#include <pipeline/SameOutputCheck.hpp>
#include <resource/MeshStreamHandle.hpp>

#include <algorithm>
#include <atomic>

// VK-1937: rock.png and rock.tga in one import both became rock.vfImage. The two were written at once, the one that
// finished last stayed, the .vfmeta could name the other one, and both were reported as imported.

using namespace import_fixture;

namespace
{
    using pipeline::findRepeatedOutputs;

    // "-" for a file that repeats none, else the index of the first one, with "s" for the same source.
    std::string repeats(const std::vector<pipeline::PlannedOutput>& files)
    {
        std::string text;
        for (const auto& repeated : findRepeatedOutputs(files))
            text += repeated ? std::to_string(repeated->firstFile) + (repeated->sameSource ? "s" : "") : "-";
        return text;
    }

    bool contains(const std::string& text, std::string_view part)
    {
        return text.find(part) != std::string::npos;
    }

    // Two folders of sources, because one folder cannot hold two files of one name.
    struct SourceFolders : ImportFolder
    {
        explicit SourceFolders(const char* name) : ImportFolder(name)
        {
            fs::create_directories(dir / "a");
            fs::create_directories(dir / "b");
        }

        std::map<std::string, std::string> outputs() const
        {
            std::map<std::string, std::string> files;
            for (const auto& entry : fs::directory_iterator(dir))
            {
                if (!entry.is_regular_file())
                    continue;
                std::ifstream file(entry.path(), std::ios::binary);
                files[entry.path().filename().string()] = {std::istreambuf_iterator<char>(file), {}};
            }
            return files;
        }

        std::string sourceOf(const std::string& asset) const
        {
            const auto metadata = asset::AssetMetadataSerializer::load(
                asset::AssetMetadataSerializer::getMetaPath((dir / asset).string()));
            REQUIRE(metadata.has_value());
            return metadata->importSourcePath;
        }
    };

    // 4x4, one block of 16 bytes.
    constexpr uint32_t dxgiBc6h = 95;
    constexpr uint32_t dxgiBc7 = 98;
    std::string dds(uint32_t dxgiFormat)
    {
        std::string bytes = "DDS ";
        for (const uint32_t value : {124u, 0x1007u, 4u, 4u, 16u, 0u, 1u}) // header size, flags, height, width, ...
            append(bytes, value, 4);
        bytes += std::string(11 * 4, '\0');
        for (const uint32_t value : {32u, 4u, 0x30315844u}) // the pixel format: "DX10"
            append(bytes, value, 4);
        bytes += std::string(5 * 4, '\0');
        append(bytes, 0x1000, 4); // a texture
        bytes += std::string(4 * 4, '\0');
        for (const uint32_t value : {dxgiFormat, 3u, 0u, 1u, 0u}) // 2D, one of them
            append(bytes, value, 4);
        return bytes + std::string(16, '\0');
    }

    const controllers::ImportFileResult& resultFor(const controllers::ImportResult& result, const fs::path& source)
    {
        const auto it = std::ranges::find_if(result.fileResults, [&](const controllers::ImportFileResult& file)
        {
            return fs::path(file.sourcePath) == source;
        });
        REQUIRE((it != result.fileResults.end()));
        return *it;
    }

    class CountingImporter : public FakeImporter
    {
    public:
        explicit CountingImporter(std::atomic<int>& processCalls) : FakeImporter(true, nullptr), calls(processCalls) {}

        void process(pipeline::ImportContext& context) override
        {
            ++calls;
            FakeImporter::process(context);
        }

    private:
        std::atomic<int>& calls;
    };
}

TEST_SUITE("ImportSameOutput")
{
    TEST_CASE("VK-1937: findRepeatedOutputs names the first file of each asset")
    {
        CHECK(repeats({}).empty());
        CHECK(repeats({{"a/rock.png", "rock.vfImage"}, {"a/tree.png", "tree.vfImage"}}) == "--");
        CHECK(repeats({{"a/rock.png", "rock.vfImage"}, {"a/rock.tga", "rock.vfImage"}}) == "-0");
        CHECK(repeats({{"a/Rock.png", "Rock.vfImage"}, {"b/rOCK.png", "rOCK.vfImage"}}) == "-0");
        CHECK(repeats({{"a/Ärger.png", "Ärger.vfImage"}, {"b/ärger.png", "ärger.vfImage"}}) == "-0");
        CHECK(repeats({{"a/rock.png", "rock.vfImage"}, {"a/rock.wav", "rock.vfAudio"}}) == "--");
        CHECK(repeats({{"a/chair.fbx", ""}, {"b/chair.fbx", ""}}) == "--");
        CHECK(repeats({{"a/chair.fbx", ""}, {"a/x/../CHAIR.fbx", ""}}) == "-0s");
        CHECK(repeats({{"a/rock.png", "rock.vfImage"},
                       {"b/rock.png", "rock.vfImage"},
                       {"a/rock.png", "rock.vfImage"}}) == "-00s");
        CHECK(repeats({{"", ""}, {"", ""}}) == "--"); // paths that are not valid
    }

    TEST_CASE("VK-1937: of two textures with one name the first is imported and the second fails")
    {
        const SourceFolders folder("VertexForge_VK1937_Textures");
        folder.put("a/rock.tga", tga(0x20));
        REQUIRE(folder.import({"a/rock.tga"}).successCount == 1);
        const std::string expected = folder.outputs().at("rock.vfImage");
        fs::remove(folder.dir / "rock.vfImage");
        fs::remove(folder.dir / "rock.vfImage.vfmeta");

        folder.put("b/ROCK.tga", tga(0x60));
        folder.put("b/tree.tga", tga(0x60));
        const auto result = folder.import({"a/rock.tga", "b/ROCK.tga", "b/tree.tga"});
        CHECK(result.successCount == 2);
        CHECK(result.failureCount == 1);
        CHECK(resultFor(result, folder.dir / "a/rock.tga").success);
        CHECK(resultFor(result, folder.dir / "b/tree.tga").success);
        const auto& refused = resultFor(result, folder.dir / "b/ROCK.tga");
        CHECK_FALSE(refused.success);
        CHECK_FALSE(refused.cancelled);
        CHECK(contains(refused.errorMessage, "rock.vfImage"));
        CHECK(contains(refused.errorMessage, (folder.dir / "a/rock.tga").string()));

        const auto outputs = folder.outputs();
        CHECK(outputs.size() == 4); // two assets, two .vfmeta
        CHECK((outputs.at("rock.vfImage") == expected));
        CHECK(fs::path(folder.sourceOf("rock.vfImage")) == folder.dir / "a/rock.tga");

        // Another import may replace it, as Reimport does.
        CHECK(folder.import({"b/ROCK.tga"}).successCount == 1);
        CHECK(fs::path(folder.sourceOf("rock.vfImage")) == folder.dir / "b/ROCK.tga");
        CHECK_FALSE((folder.outputs().at("rock.vfImage") == expected));
        CHECK(folder.outputs().size() == 4); // the asset keeps its name, and there is no ROCK.vfImage
    }

    TEST_CASE("VK-1937: an HDR dds beside an image of its name is no repeat, another dds is")
    {
        for (const std::vector<std::string>& names : {std::vector<std::string>{"sky.dds", "sky.tga"},
                                                      std::vector<std::string>{"sky.tga", "sky.dds"}})
        {
            CAPTURE(names[0]);
            const SourceFolders folder("VertexForge_VK1937_Dds");
            folder.put("sky.tga", tga(0x20));
            folder.put("sky.dds", dds(dxgiBc6h));
            const auto hdr = folder.import(names);
            for (const auto& file : hdr.fileResults)
                CHECK_MESSAGE(file.success, file.errorMessage);
            CHECK(hdr.successCount == 2);
            CHECK(folder.outputs().contains("sky.vfHdr"));
            CHECK(folder.outputs().contains("sky.vfImage"));

            folder.put("sky.dds", dds(dxgiBc7));
            const auto ldr = folder.import(names);
            CHECK(ldr.successCount == 1);
            REQUIRE(ldr.failureCount == 1);
            const auto& refused = ldr.fileResults[ldr.fileResults[0].success ? 1 : 0];
            CHECK_MESSAGE(contains(refused.errorMessage, "was already written by"), refused.errorMessage);
        }
    }

    TEST_CASE("VK-1937: the refused file names the earlier one, which may have failed itself")
    {
        const SourceFolders folder("VertexForge_VK1937_BrokenFirst");
        folder.put("rock.bmp", brokenBmp());
        folder.put("rock.tga", tga(0x20));
        const auto result = folder.import({"rock.bmp", "rock.tga"});
        CHECK(result.failureCount == 2);
        const auto& refused = resultFor(result, folder.dir / "rock.tga");
        CHECK_MESSAGE(contains(refused.errorMessage, "comes before it in the list"), refused.errorMessage);
        CHECK_MESSAGE(contains(refused.errorMessage, "Import it again if that one failed"), refused.errorMessage);
        CHECK(folder.import({"rock.tga"}).successCount == 1);
    }

    TEST_CASE("VK-1937: a path that is not valid UTF-8 fails alone")
    {
        const SourceFolders folder("VertexForge_VK1937_BadPath");
        folder.put("rock.tga", tga(0x20));
        importConfig::ImportConfig config;
        config.compressionMode = importConfig::TextureCompressionMode::Uncompressed;
        std::vector<importConfig::ImportFiles> files;
        files.emplace_back(folder.dir.string() + "/bad\xff\xfe.tga", config);
        files.emplace_back((folder.dir / "rock.tga").string(), config);
        files.emplace_back(folder.dir.string() + "/worse\xff\xfe.tga", config);
        const auto mixed = controllers::Import::importFilesInto(files, folder.dir.string());
        CHECK(mixed.successCount == 1);
        CHECK(mixed.failureCount == 2);
        for (const auto& file : mixed.fileResults)
            CHECK(file.success == contains(file.sourcePath, "rock.tga"));
    }

    TEST_CASE("VK-1937: a file that is listed twice is imported once")
    {
        const SourceFolders folder("VertexForge_VK1937_Twice");
        folder.put("a/chair.obj", triangleObj);
        const auto result = folder.import({"a/chair.obj", "a/chair.obj"});
        CHECK(result.successCount == 1);
        CHECK(result.failureCount == 1);
        CHECK(std::ranges::any_of(result.fileResults, [](const controllers::ImportFileResult& file)
        {
            return !file.success && contains(file.errorMessage, "is in this import twice");
        }));
    }

    // Which of the two finishes first changes from run to run, but the .vfmeta must always name the one that stayed.
    TEST_CASE("VK-1937: of two models with one name one is imported, and its .vfmeta names it")
    {
        for (int run = 0; run < 20; ++run)
        {
            CAPTURE(run);
            const SourceFolders folder("VertexForge_VK1937_Models");
            folder.put("a/chair.obj", triangleObj);
            folder.put("b/chair.obj", quadObj);
            const auto result = folder.import({"a/chair.obj", "b/chair.obj"});
            CHECK(result.successCount == 1);
            REQUIRE(result.failureCount == 1);

            std::string asset;
            for (const auto& file : result.fileResults)
            {
                if (file.success)
                    asset = fs::path(file.outputPath).filename().string();
                else
                    CHECK_MESSAGE(contains(file.errorMessage, "was already written by"), file.errorMessage);
            }
            const auto stream = resource::MeshStreamResource::openStream((folder.dir / asset).string());
            REQUIRE((stream != nullptr));
            const bool isTriangle = stream->getHeader().submeshes.at(0).lods[0].indexCount == 3;
            CHECK(fs::path(folder.sourceOf(asset)) == folder.dir / (isTriangle ? "a/chair.obj" : "b/chair.obj"));
            CHECK(folder.outputs().size() == 2); // no temporary file of the refused one
        }
    }

    TEST_CASE("VK-1937: two models with one name and different meshes are both imported")
    {
        const SourceFolders folder("VertexForge_VK1937_SplitModels");
        folder.put("a/set.obj", twoMeshObj);
        folder.put("b/set.obj", std::regex_replace(std::string(twoMeshObj), std::regex("Tri"), "Other"));
        const auto result = folder.import({"a/set.obj", "b/set.obj"});
        CHECK(result.failureCount == 0);
        CHECK(result.successCount == 4);
    }

    TEST_CASE("VK-1937: the importer of a repeated file is not called")
    {
        std::atomic<int> calls{0};
        const SourceFolders folder("VertexForge_VK1937_Plugin");
        const std::string owner = "test_import_same_output";
        controllers::Import::registerImporter(std::make_unique<CountingImporter>(calls), owner);
        folder.put("a/thing.vftestfmt", "VFTESTFMT one");
        folder.put("b/thing.vftestfmt", "VFTESTFMT two");
        const auto result = folder.import({"a/thing.vftestfmt", "b/thing.vftestfmt"});
        controllers::Import::unregisterImportersByOwner(owner);
        CHECK(calls == 1);
        CHECK(result.successCount == 1);
        CHECK(result.failureCount == 1);
    }
}
