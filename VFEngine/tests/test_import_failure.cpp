#include "test_import_fixture.hpp"

#include <asset/AssetMetadataSerializer.hpp>
#include <procedural/generator/HeightmapGenerator.hpp>
#include <resource/MeshStreamHandle.hpp>
#include <types/MeshSocketWriter.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

// VK-1903: the import writers truncated the old asset and only logged when the file could not be written, so a
// reimport of an asset in use was a success with an old, empty or cut-off file. Now a file writes everything beside
// its targets and swaps it in at the end, or fails and leaves every old asset as it was.

using namespace import_fixture;

namespace
{
    bool contains(const std::string& text, std::string_view part)
    {
        return text.find(part) != std::string::npos;
    }

    struct Asset
    {
        const char* what;
        const char* source;
        std::string first;
        std::string second;
        Options options;
    };

    std::vector<Asset> assetKinds()
    {
        return {
            {"split meshes", "two.obj", std::string(twoMeshObj), taller(twoMeshObj), {}},
            {"combined mesh", "two.obj", std::string(twoMeshObj), taller(twoMeshObj), {{"combineMeshes", true}}},
            {"fractured mesh", "cube.obj", std::string(cubeObj), taller(cubeObj),
             {{"generateFractureData", true}, {"fractureFragmentCount", int32_t{6}}, {"fractureRandomSeed", int32_t{7}}}},
            {"clip", "move.dae", std::string(clipDae),
             std::regex_replace(std::string(clipDae), std::regex("0 0 0  1 0 0"), "0 0 0  5 0 0"), {}},
            {"texture", "rock.tga", tga(0x20), tga(0x60), {}},
            {"audio", "beep.wav", wav(100), wav(300), {}},
        };
    }

    constexpr auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;

    // Makes a file unwritable in one of three ways.
    struct Obstacle
    {
        fs::path path;
        std::ifstream reader;
        bool readOnly = false;

        Obstacle(const fs::path& target, std::string_view kind) : path(target)
        {
            if (kind == "read-only")
            {
                fs::permissions(path, allWrite, fs::perm_options::remove);
                readOnly = true;
            }
            else if (kind == "in use")
            {
                reader.open(path, std::ios::binary);
                REQUIRE(reader.is_open());
            }
        }
        ~Obstacle()
        {
            std::error_code ec;
            if (readOnly)
                fs::permissions(path, allWrite, fs::perm_options::add, ec);
        }
        Obstacle(const Obstacle&) = delete;
        Obstacle& operator=(const Obstacle&) = delete;
    };

    const controllers::ImportFileResult* firstFailure(const controllers::ImportResult& result)
    {
        const auto it = std::ranges::find_if(result.fileResults, [](const auto& r) { return !r.success; });
        return it == result.fileResults.end() ? nullptr : &*it;
    }

    // Flat, 48 x 48 quads: far more bytes than a stream buffers.
    std::string gridObj()
    {
        constexpr int side = 48;
        std::string obj = "o Grid\nvt 0 0\nvn 0 0 1\n";
        for (int y = 0; y <= side; ++y)
            for (int x = 0; x <= side; ++x)
                obj += "v " + std::to_string(x) + " " + std::to_string(y) + " 0\n";
        for (int y = 0; y < side; ++y)
        {
            for (int x = 0; x < side; ++x)
            {
                const int corner = y * (side + 1) + x + 1;
                obj += "f";
                for (const int v : {corner, corner + 1, corner + side + 2, corner + side + 1})
                    obj += " " + std::to_string(v) + "/1/1";
                obj += "\n";
            }
        }
        return obj;
    }

    // Two assets from one file, written as AssetImporter::process() asks a plugin to.
    class TwoAssetImporter : public import::AssetImporter
    {
    public:
        std::vector<import::FormatInfo> formats() const override
        {
            return {{"VFTWOFMT", "Test Files", {"vftwofmt"}, "vfTestOut", resource::AssetType::COUNT, 1000}};
        }

        bool matches(const std::string& fileType, const import::DetectionInput& input) const override
        {
            constexpr std::string_view signature = "VFTWOFMT";
            return fileType == "VFTWOFMT" && input.header.size() >= signature.size() &&
                std::string(input.header.begin(), input.header.begin() + signature.size()) == signature;
        }

        void process(pipeline::ImportContext& context) override
        {
            std::ifstream source(context.file.path, std::ios::binary);
            const std::string bytes{std::istreambuf_iterator<char>(source), {}};
            for (const char* name : {"first.vfTestOut", "second.vfTestOut"})
            {
                const std::string path = (fs::path(context.location) / name).string();
                context.writeOutput(path, bytes);
                context.outputFiles.push_back({path});
                if (contains(bytes, "broken"))
                    throw std::runtime_error("the second part is broken");
            }
        }
    };

    // Holds the import of "first" back until "second" has its .vfmeta. Two files are imported at once.
    class SidecarWaitImporter : public import::AssetImporter
    {
    public:
        explicit SidecarWaitImporter(std::atomic<bool>& seen) : sidecarSeen(seen) {}

        std::vector<import::FormatInfo> formats() const override
        {
            return {{"VFWAITFMT", "Test Files", {"vfwaitfmt"}, "vfTestOut", resource::AssetType::Texture, 1000}};
        }

        bool matches(const std::string& fileType, const import::DetectionInput&) const override
        {
            return fileType == "VFWAITFMT";
        }

        void process(pipeline::ImportContext& context) override
        {
            const fs::path folder(context.location);
            context.writeOutput((folder / (context.fileName + ".vfTestOut")).string(), "asset");
            if (context.fileName != "first")
                return;
            const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!sidecarSeen && std::chrono::steady_clock::now() < giveUp)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                sidecarSeen = fs::exists(folder / "second.vfTestOut.vfmeta");
            }
        }

    private:
        std::atomic<bool>& sidecarSeen;
    };

    // One asset through writeOutput, and one that it writes itself, as a plugin may.
    class OwnFileImporter : public import::AssetImporter
    {
    public:
        std::vector<import::FormatInfo> formats() const override
        {
            return {{"VFOWNFMT", "Test Files", {"vfownfmt"}, "vfTestOut", resource::AssetType::Texture, 1000}};
        }

        bool matches(const std::string& fileType, const import::DetectionInput&) const override
        {
            return fileType == "VFOWNFMT";
        }

        void process(pipeline::ImportContext& context) override
        {
            const fs::path folder(context.location);
            context.writeOutput((folder / "staged.vfTestOut").string(), "asset");
            std::ofstream(folder / "own.vfTestOut", std::ios::binary) << "asset";
            for (const char* name : {"own.vfTestOut", "staged.vfTestOut"})
                context.outputFiles.push_back({(folder / name).string()});
        }
    };

    struct TwoAssetImporterScope
    {
        TwoAssetImporterScope()
        {
            controllers::Import::registerImporter(std::make_unique<TwoAssetImporter>(), "test_import_failure");
        }
        ~TwoAssetImporterScope() { controllers::Import::unregisterImportersByOwner("test_import_failure"); }
        TwoAssetImporterScope(const TwoAssetImporterScope&) = delete;
        TwoAssetImporterScope& operator=(const TwoAssetImporterScope&) = delete;
    };
}

TEST_SUITE("ImportFailure")
{
    TEST_CASE("VK-1938: what an importer writes with writeOutput is replaced together or not at all")
    {
        const ImportFolder folder("VertexForge_VK1938_WriteOutput");
        const TwoAssetImporterScope importer;
        const std::string bytes = "VFTWOFMT one\r\n" + std::string(3, '\0') + "\n";
        folder.put("pair.vftwofmt", bytes);
        const auto first = folder.import({"pair.vftwofmt"});
        CHECK(first.failureCount == 0);
        CHECK(first.fileResults.size() == 2);
        auto before = folder.snapshot();
        CHECK((before.at("first.vfTestOut") == bytes));
        CHECK((before.at("second.vfTestOut") == bytes));
        CHECK(before.size() == 3); // no temporary file

        SUBCASE("the importer throws after its first asset")
        {
            folder.put("pair.vftwofmt", "VFTWOFMT broken");
            before = folder.snapshot();
            const auto result = folder.import({"pair.vftwofmt"});
            CHECK(result.successCount == 0);
            CHECK(result.failureCount == 1);
            REQUIRE((firstFailure(result) != nullptr));
            CHECK(firstFailure(result)->errorMessage == "Processing failed: the second part is broken");
            CHECK((folder.snapshot() == before));
        }
        SUBCASE("the second asset is in use")
        {
            folder.put("pair.vftwofmt", "VFTWOFMT two");
            before = folder.snapshot();
            {
                const Obstacle inUse(folder.dir / "second.vfTestOut", "in use");
                const auto result = folder.import({"pair.vftwofmt"});
                CHECK(result.successCount == 0);
                CHECK(result.failureCount == 1);
                REQUIRE((firstFailure(result) != nullptr));
                CHECK(contains(firstFailure(result)->errorMessage, "second.vfTestOut"));
            }
            CHECK((folder.snapshot() == before));

            CHECK(folder.import({"pair.vftwofmt"}).failureCount == 0);
            CHECK((folder.snapshot().at("first.vfTestOut") == "VFTWOFMT two"));
            CHECK((folder.snapshot().at("second.vfTestOut") == "VFTWOFMT two"));
        }
        SUBCASE("the folder is missing")
        {
            importConfig::ImportConfig config;
            const auto result = controllers::Import::importFilesInto(
                {importConfig::ImportFiles((folder.dir / "pair.vftwofmt").string(), config)},
                (folder.dir / "missing").string());
            CHECK(result.failureCount == 1);
            REQUIRE((firstFailure(result) != nullptr));
            CHECK(contains(firstFailure(result)->errorMessage, "first.vfTestOut"));
        }
    }

    TEST_CASE("VK-1903: a reimport over an asset in use fails, says so and changes nothing")
    {
        for (const Asset& asset : assetKinds())
        {
            CAPTURE(asset.what);
            const ImportFolder folder("VertexForge_VK1903_InUse");
            folder.put(asset.source, asset.first);
            const auto first = folder.import({asset.source}, asset.options);
            CHECK(first.failureCount == 0);
            REQUIRE_FALSE(first.fileResults.empty());

            folder.put(asset.source, asset.second);
            const auto before = folder.snapshot();

            // The last output: with several, the ones before it must not be replaced either.
            const std::string held = first.fileResults.back().outputPath;
            REQUIRE(fs::exists(held));
            std::ifstream reader(held, std::ios::binary); // does not share deletion, like most programs
            REQUIRE(reader.is_open());

            const auto blocked = folder.import({asset.source}, asset.options);
            reader.close();
            CHECK(blocked.successCount == 0);
            CHECK(blocked.failureCount == 1);
            REQUIRE(blocked.fileResults.size() == 1);
            CHECK_FALSE(blocked.fileResults[0].success);
            CHECK_FALSE(blocked.fileResults[0].cancelled);
            CHECK(blocked.fileResults[0].sourcePath == (folder.dir / asset.source).string());
            CHECK_MESSAGE(contains(blocked.fileResults[0].errorMessage, fs::path(held).filename().string()),
                          blocked.fileResults[0].errorMessage);
            CHECK((folder.snapshot() == before));

            const auto again = folder.import({asset.source}, asset.options);
            CHECK(again.failureCount == 0);
            CHECK(again.successCount == first.successCount);
            const auto after = folder.snapshot();
            CHECK(after.size() == before.size());
            for (const auto& result : again.fileResults) // the sources do differ
            {
                const std::string name = fs::path(result.outputPath).filename().string();
                CAPTURE(name);
                CHECK((after.at(name) != before.at(name)));
            }
        }
    }

    // Replacing the file by rename alone would break this: the renderer holds the mesh it streams open.
    TEST_CASE("VK-1903: a mesh the renderer holds open can be reimported, and its handle keeps the old one")
    {
        const ImportFolder folder("VertexForge_VK1903_Streamed");
        folder.put("tank.obj", triangleObj);
        const auto first = folder.import({"tank.obj"});
        REQUIRE(first.successCount == 1);
        const std::string mesh = first.fileResults[0].outputPath;

        const auto streamed = resource::MeshStreamResource::openStream(mesh);
        REQUIRE((streamed != nullptr));

        folder.put("tank.obj", quadObj);
        const auto second = folder.import({"tank.obj"});
        CHECK(second.failureCount == 0);
        CHECK(second.successCount == 1);

        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        REQUIRE(streamed->readLODLevel(0, 0, vertices, indices));
        CHECK(indices.size() == 3);

        const auto reopened = resource::MeshStreamResource::openStream(mesh);
        REQUIRE((reopened != nullptr));
        REQUIRE(reopened->readLODLevel(0, 0, vertices, indices));
        CHECK(indices.size() == 6);
    }

    TEST_CASE("VK-1903: a source that cannot be read fails and leaves the asset and its .vfmeta alone")
    {
        struct Case
        {
            const char* what;
            const char* good;
            std::string goodBytes;
            const char* broken; // the same stem, so the same asset
            std::string brokenBytes;
        };
        const Case cases[] = {
            {"mesh", "tank.obj", std::string(triangleObj), "tank.glb", brokenGlb()},
            {"texture", "tank.tga", tga(0x20), "tank.bmp", brokenBmp()},
            {"audio", "tank.wav", wav(100), "tank.wav", brokenWav()},
        };
        for (const Case& test : cases)
        {
            CAPTURE(test.what);
            const ImportFolder folder("VertexForge_VK1903_Broken");
            folder.put(test.good, test.goodBytes);
            REQUIRE(folder.import({test.good}).successCount == 1);

            folder.put(test.broken, test.brokenBytes);
            const auto before = folder.snapshot();
            const auto result = folder.import({test.broken});
            CHECK(result.successCount == 0);
            CHECK(result.failureCount == 1);
            REQUIRE(result.fileResults.size() == 1);
            CHECK_FALSE(result.fileResults[0].success);
            CHECK_MESSAGE(contains(result.fileResults[0].errorMessage, "could not read"),
                          result.fileResults[0].errorMessage);
            CHECK((folder.snapshot() == before));
        }
    }

    TEST_CASE("VK-1903: one bad file does not fail the others of its batch")
    {
        const ImportFolder folder("VertexForge_VK1903_Batch");
        folder.put("a.tga", tga(0x20));
        folder.put("b.bmp", brokenBmp());
        folder.put("c.tga", tga(0x40));
        const auto result = folder.import({"a.tga", "b.bmp", "c.tga"});
        CHECK(result.successCount == 2);
        CHECK(result.failureCount == 1);
        REQUIRE(result.fileResults.size() == 3);
        CHECK(result.fileResults[0].success);
        CHECK_FALSE(result.fileResults[1].success);
        CHECK(result.fileResults[1].sourcePath == (folder.dir / "b.bmp").string());
        CHECK(result.fileResults[2].success);
    }

    TEST_CASE("VK-1903: a material texture that cannot be read is skipped, not reported from an earlier import")
    {
        const ImportFolder folder("VertexForge_VK1903_Material");
        folder.put("tank.obj", "mtllib tank.mtl\n" + std::regex_replace(std::string(triangleObj), std::regex("\nf "),
                                                                        "\nusemtl Paint\nf "));
        folder.put("tank.mtl", "newmtl Paint\nKd 1 1 1\nmap_Kd surface.tga\n");
        folder.put("surface.tga", tga(0x20));
        const Options options{{"importMaterialTextures", true}};
        const auto textures = [](const controllers::ImportResult& result)
        {
            return std::ranges::count_if(result.fileResults, [](const controllers::ImportFileResult& r)
            {
                return r.assetType == resource::AssetType::Texture;
            });
        };

        const auto first = folder.import({"tank.obj"}, options);
        CHECK(first.failureCount == 0);
        REQUIRE(textures(first) == 1);

        // The same stem, so the old .vfImage has the name the new texture would get.
        folder.put("tank.mtl", "newmtl Paint\nKd 1 1 1\nmap_Kd surface.bmp\n");
        folder.put("surface.bmp", brokenBmp());
        const auto second = folder.import({"tank.obj"}, options);
        CHECK(second.failureCount == 0);
        CHECK(second.successCount == 1);
        CHECK(textures(second) == 0);
    }

    TEST_CASE("VK-1903: a file with only animations gives its clips, with and without \"Animation Only\"")
    {
        for (const bool animationOnly : {false, true})
        {
            CAPTURE(animationOnly);
            const ImportFolder folder("VertexForge_VK1903_ClipOnly");
            folder.put("move.dae", clipDae);
            const auto result = folder.import({"move.dae"}, {{"animationOnly", animationOnly}});
            CHECK(result.failureCount == 0);
            REQUIRE(result.fileResults.size() == 1);
            CHECK((result.fileResults[0].assetType == resource::AssetType::Animation));
            CHECK(fs::exists(result.fileResults[0].outputPath));
            CHECK_FALSE(fs::exists(folder.dir / "move.vfMesh")); // Assimp's placeholder for the skeleton
        }
    }

    TEST_CASE("VK-1903: an importer that wrote no asset failed")
    {
        const ImportFolder folder("VertexForge_VK1903_NoOutput");
        folder.put("thing.vftestfmt", "VFTESTFMT");
        {
            const FakeImporterScope importer(false);
            const auto result = folder.import({"thing.vftestfmt"});
            CHECK(result.successCount == 0);
            CHECK(result.failureCount == 1);
            REQUIRE(result.fileResults.size() == 1);
            CHECK(contains(result.fileResults[0].errorMessage, "thing.vfTestOut"));
        }
        const FakeImporterScope importer(true);
        const auto result = folder.import({"thing.vftestfmt"});
        CHECK(result.successCount == 1);
        CHECK(result.failureCount == 0);
    }

    TEST_CASE("VK-1903: sockets that cannot be saved leave the mesh whole")
    {
        const ImportFolder folder("VertexForge_VK1903_Sockets");
        folder.put("tank.obj", triangleObj);
        const auto imported = folder.import({"tank.obj"});
        REQUIRE(imported.successCount == 1);
        const std::string mesh = imported.fileResults[0].outputPath;

        animator::SocketDefinition socket;
        socket.name = "Muzzle";
        const auto before = folder.snapshot();
        std::ifstream reader(mesh, std::ios::binary);
        REQUIRE(reader.is_open());
        CHECK_FALSE(types::MeshSocketWriter::saveSocketsToMesh(mesh, {socket}));
        reader.close();
        CHECK((folder.snapshot() == before));

        CHECK(types::MeshSocketWriter::saveSocketsToMesh(mesh, {socket}));
        const auto stream = resource::MeshStreamResource::openStream(mesh);
        REQUIRE((stream != nullptr));
        resource::SkeletonData skeleton;
        REQUIRE(stream->readSockets(skeleton));
        REQUIRE(skeleton.sockets.size() == 1);
        CHECK(skeleton.sockets[0].name == "Muzzle");
    }

    TEST_CASE("VK-1903: a .vfmeta that cannot be written is an error beside the imported asset")
    {
        for (const char* kind : {"read-only", "in use", "damaged"})
        {
            CAPTURE(kind);
            const ImportFolder folder("VertexForge_VK1903_Sidecar");
            folder.put("rock.tga", tga(0x20));
            const auto first = folder.import({"rock.tga"});
            REQUIRE(first.successCount == 1);
            CHECK(first.failureCount == 0);
            const std::string asset = fs::path(first.fileResults[0].outputPath).filename().string();
            const std::string sidecar = asset + ".vfmeta";
            if (std::string_view(kind) == "damaged")
                folder.put(sidecar, "not json");
            folder.put("rock.tga", tga(0x60));
            const auto before = folder.snapshot();

            controllers::ImportResult second;
            {
                const Obstacle obstacle(folder.dir / sidecar, kind);
                second = folder.import({"rock.tga"});
            }
            CHECK(second.successCount == 1);
            CHECK(second.failureCount == 1);
            REQUIRE(second.fileResults.size() == 2);
            CHECK(second.fileResults[0].success);
            const auto* failure = firstFailure(second);
            REQUIRE((failure != nullptr));
            CHECK(failure->sourcePath == (folder.dir / "rock.tga").string());
            CHECK_MESSAGE(contains(failure->errorMessage, ".vfmeta"), failure->errorMessage);

            const auto after = folder.snapshot();
            CHECK(after.size() == before.size());
            CHECK((after.at(asset) != before.at(asset)));
            CHECK((after.at(sidecar) == before.at(sidecar))); // the GUID every reference uses
        }
    }

    TEST_CASE("VK-1956: an asset gets its .vfmeta with its own commit, not when the files before it are done")
    {
        const ImportFolder folder("VertexForge_VK1956_Sidecar");
        folder.put("first.vfwaitfmt", "VFWAITFMT");
        folder.put("second.vfwaitfmt", "VFWAITFMT");
        std::atomic<bool> sidecarSeen{false};
        controllers::Import::registerImporter(std::make_unique<SidecarWaitImporter>(sidecarSeen), "test_import_failure");
        const auto result = folder.import({"first.vfwaitfmt", "second.vfwaitfmt"}, {{"tint", int32_t{3}}});
        controllers::Import::unregisterImportersByOwner("test_import_failure");

        CHECK(sidecarSeen);
        CHECK(result.successCount == 2);
        CHECK(result.failureCount == 0);
        for (const char* name : {"first", "second"})
        {
            CAPTURE(name);
            const fs::path asset = folder.dir / (std::string(name) + ".vfTestOut");
            const auto metadata =
                asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(asset.string()));
            REQUIRE(metadata.has_value());
            CHECK((metadata->type == resource::AssetType::Texture));
            CHECK(metadata->importSourcePath == (folder.dir / (std::string(name) + ".vfwaitfmt")).string());
            CHECK(metadata->importOptions.contains("tint"));
        }
    }

    TEST_CASE("VK-1956: a refused commit reports no asset as imported, because none gets its .vfmeta")
    {
        const ImportFolder folder("VertexForge_VK1956_Refused");
        folder.put("pair.vfownfmt", "VFOWNFMT");
        folder.put("staged.vfTestOut", "old");
        controllers::Import::registerImporter(std::make_unique<OwnFileImporter>(), "test_import_failure");
        controllers::ImportResult refused;
        {
            const Obstacle inUse(folder.dir / "staged.vfTestOut", "in use");
            refused = folder.import({"pair.vfownfmt"});
        }
        const bool sidecarOfRefused = folder.snapshot().contains("own.vfTestOut.vfmeta");
        const auto imported = folder.import({"pair.vfownfmt"});
        controllers::Import::unregisterImportersByOwner("test_import_failure");

        CHECK(refused.successCount == 0);
        CHECK(refused.failureCount == 1);
        REQUIRE((firstFailure(refused) != nullptr));
        CHECK(contains(firstFailure(refused)->errorMessage, "staged.vfTestOut"));
        CHECK_FALSE(sidecarOfRefused);

        CHECK(imported.successCount == 2);
        CHECK(imported.failureCount == 0);
        for (const char* sidecar : {"own.vfTestOut.vfmeta", "staged.vfTestOut.vfmeta"})
            CHECK(folder.snapshot().contains(sidecar));
    }

    TEST_CASE("VK-1903: a fractured mesh with an unreadable .vfmeta gets no new GUID")
    {
        const Options options{{"generateFractureData", true}, {"fractureFragmentCount", int32_t{6}},
                              {"fractureRandomSeed", int32_t{7}}};
        const ImportFolder folder("VertexForge_VK1903_FractureSidecar");
        folder.put("rock.obj", cubeObj);
        REQUIRE(folder.import({"rock.obj"}, options).failureCount == 0);
        const std::string sidecar = "rock_fractured.vfMesh.vfmeta";

        folder.put(sidecar, "not json");
        const auto damaged = folder.import({"rock.obj"}, options);
        const auto* failure = firstFailure(damaged);
        REQUIRE((failure != nullptr));
        CHECK_MESSAGE(contains(failure->errorMessage, "cannot read"), failure->errorMessage);
        CHECK_MESSAGE(contains(failure->errorMessage, sidecar), failure->errorMessage);
        CHECK(folder.snapshot().at(sidecar) == "not json");

        folder.put(sidecar, R"({"guid":"0"})"); // from before VK-1847: there is no GUID to lose
        CHECK(folder.import({"rock.obj"}, options).failureCount == 0);
        const auto metadata = asset::AssetMetadataSerializer::load(folder.dir / sidecar);
        REQUIRE(metadata.has_value());
        CHECK(metadata->fractureData.has_value());
    }

    TEST_CASE("VK-1903: AssetMetadataSerializer::save says when it could not, and keeps the old file whole")
    {
        using asset::AssetMetadataSerializer;
        const ImportFolder folder("VertexForge_VK1903_SaveMeta");
        const fs::path path = folder.dir / "rock.vfMesh.vfmeta";
        asset::AssetMetadata metadata;
        metadata.guid = asset::AssetGUID::generate();
        metadata.type = resource::AssetType::Mesh;
        metadata.importSourcePath = "D:/art/rock.fbx";
        REQUIRE(AssetMetadataSerializer::save(metadata, path));
        const auto before = folder.snapshot();

        const std::string& text = before.at("rock.vfMesh.vfmeta");
        size_t lines = 0;
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] != '\n')
                continue;
            ++lines;
            CHECK((i > 0 && text[i - 1] == '\r')); // as before, so that a project under version control sees no change
        }
        CHECK(lines > 0);

        asset::AssetMetadata changed = metadata;
        changed.importSourcePath = "D:/art/other.fbx";
        for (const char* kind : {"read-only", "in use"})
        {
            CAPTURE(kind);
            const Obstacle obstacle(path, kind);
            CHECK_FALSE(AssetMetadataSerializer::save(changed, path));
            CHECK((folder.snapshot() == before));
        }
        CHECK_FALSE(AssetMetadataSerializer::save(changed, folder.dir / "missing" / "rock.vfMesh.vfmeta"));

        CHECK(AssetMetadataSerializer::save(changed, path));
        const auto loaded = AssetMetadataSerializer::load(path);
        REQUIRE(loaded.has_value());
        CHECK(loaded->guid == metadata.guid);
        CHECK(loaded->importSourcePath == "D:/art/other.fbx");
        CHECK(folder.snapshot().size() == 1);
    }

    TEST_CASE("VK-1903: a fracture that fails is an error, and says that the fractured mesh is an old one")
    {
        const Options options{{"generateFractureData", true}, {"fractureFragmentCount", int32_t{6}},
                              {"fractureRandomSeed", int32_t{7}}};
        const ImportFolder folder("VertexForge_VK1903_Fracture");
        folder.put("rock.obj", cubeObj);
        const auto first = folder.import({"rock.obj"}, options);
        CHECK(first.failureCount == 0);
        REQUIRE(first.successCount == 2);
        const auto before = folder.snapshot();
        REQUIRE(before.contains("rock_fractured.vfMesh"));

        folder.put("rock.obj", triangleObj);
        const auto second = folder.import({"rock.obj"}, options);
        CHECK(second.successCount == 1);
        CHECK(second.failureCount == 1);
        const auto* failure = firstFailure(second);
        REQUIRE((failure != nullptr));
        CHECK_MESSAGE(contains(failure->errorMessage, "fewer than 4 triangles"), failure->errorMessage);
        CHECK_MESSAGE(contains(failure->errorMessage, "rock_fractured.vfMesh"), failure->errorMessage);
        for (const auto& result : second.fileResults) // never listed as written
            CHECK_FALSE(contains(result.outputPath, "_fractured"));

        const auto after = folder.snapshot();
        CHECK((after.at("rock_fractured.vfMesh") == before.at("rock_fractured.vfMesh")));
        CHECK((after.at("rock_fractured.vfMesh.vfmeta") == before.at("rock_fractured.vfMesh.vfmeta")));
        CHECK((after.at("rock.vfMesh") != before.at("rock.vfMesh")));

        const ImportFolder fresh("VertexForge_VK1903_FractureFresh");
        fresh.put("rock.obj", triangleObj);
        const auto none = fresh.import({"rock.obj"}, options);
        CHECK(none.successCount == 1);
        CHECK(none.failureCount == 1);
        const auto* noFracture = firstFailure(none);
        REQUIRE((noFracture != nullptr));
        CHECK_MESSAGE(!contains(noFracture->errorMessage, "_fractured"), noFracture->errorMessage);
    }

    TEST_CASE("VK-1903: a read that failed does not fail the later reads of the same open mesh")
    {
        const ImportFolder folder("VertexForge_VK1903_ReadAgain");
        folder.put("grid.obj", gridObj());
        const auto imported = folder.import({"grid.obj"});
        REQUIRE(imported.successCount == 1);
        const fs::path mesh = imported.fileResults[0].outputPath;
        animator::SocketDefinition socket;
        socket.name = "Muzzle";
        REQUIRE(types::MeshSocketWriter::saveSocketsToMesh(mesh.string(), {socket}));

        const std::string bytes = folder.snapshot().at(mesh.filename().string());
        const auto stream = resource::MeshStreamResource::openStream(mesh.string());
        REQUIRE((stream != nullptr));
        REQUIRE(stream->hasMeshletData());
        REQUIRE(stream->hasSocketData());

        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        const auto failOneRead = [&]
        {
            folder.put(mesh.filename().string(), ""); // in place: the handle sees it
            CHECK_FALSE(stream->readLODLevel(0, 0, vertices, indices));
            folder.put(mesh.filename().string(), bytes);
        };

        failOneRead();
        resource::SubmeshMeshletData meshlets;
        CHECK(stream->readMeshletData(0, meshlets));
        CHECK_FALSE(meshlets.meshlets.empty());

        failOneRead();
        resource::ConvexDecompositionData convex;
        CHECK(stream->readConvexDecomposition(0, convex));

        failOneRead();
        resource::SkeletonData skeleton;
        CHECK(stream->readSockets(skeleton));
        REQUIRE(skeleton.sockets.size() == 1);
        CHECK(skeleton.sockets[0].name == "Muzzle");

        failOneRead();
        CHECK(stream->readLODLevel(0, 0, vertices, indices));
        CHECK(indices.size() == 48 * 48 * 6);
    }

    TEST_CASE("VK-1903: a generated heightmap replaces its file whole or not at all")
    {
        const ImportFolder folder("VertexForge_VK1903_Heightmap");
        procedural::HeightmapResult map;
        map.width = 4;
        map.height = 4;
        map.rgbaData.assign(4 * 4 * 4, 0x20);
        const fs::path path = folder.dir / "hills.vfImage";
        REQUIRE(procedural::HeightmapGenerator::saveAsVFImage(map, path.string()));
        const auto before = folder.snapshot();
        CHECK(before.size() == 1);

        map.rgbaData.assign(4 * 4 * 4, 0x60);
        {
            const Obstacle obstacle(path, "in use");
            std::string error;
            CHECK_FALSE(procedural::HeightmapGenerator::saveAsVFImage(map, path.string(), &error));
            CHECK_MESSAGE(contains(error, "hills.vfImage' is in use"), error);
        }
        CHECK((folder.snapshot() == before));
        std::string noFolder;
        CHECK_FALSE(procedural::HeightmapGenerator::saveAsVFImage(map, (folder.dir / "missing" / "hills.vfImage").string(),
                                                                  &noFolder));
        CHECK_MESSAGE(contains(noFolder, "cannot write"), noFolder);
        std::string noImage;
        CHECK_FALSE(procedural::HeightmapGenerator::saveAsVFImage({}, path.string(), &noImage));
        CHECK_FALSE(noImage.empty());
        CHECK(procedural::HeightmapGenerator::saveAsVFImage(map, path.string()));
        CHECK((folder.snapshot() != before));
        CHECK(folder.snapshot().size() == 1);
    }
}
