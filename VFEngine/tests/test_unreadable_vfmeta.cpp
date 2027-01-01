#include "test_world_service_fixture.hpp"

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <asset/AssetRef.hpp>
#include <events/asset/AssetDatabaseEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <impl/asset/AssetDatabaseServiceImpl.hpp>
#include <impl/scene/TerrainAssetMetadata.hpp>
#include <resource/AssetTypes.hpp>
#include <serialization/SceneSerialization.hpp>
#include <windows/asset/GeneratedTextureAsset.hpp>
#include <windows/vegetation/ScatterProfileAssetIO.hpp>

#include <cstdio>
#include <fstream>
#include <share.h>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1903: a .vfmeta that another program holds for a moment does not load. The callers of load() took that for a
// missing file and saved one with a new GUID. That used to fail on the same lock; now save() waits until the file is
// free, so every reference to the asset broke. A new GUID is made only when there is no .vfmeta, or a readable one
// without a GUID.

namespace
{
    namespace fs = std::filesystem;
    using asset::AssetDatabase;
    using asset::AssetGUID;
    using asset::AssetMetadataSerializer;
    using resource::AssetType;

    struct AssetFolder
    {
        fs::path dir;

        explicit AssetFolder(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            AssetDatabase::instance().clear();
        }
        ~AssetFolder()
        {
            AssetDatabase::instance().clear();
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        AssetFolder(const AssetFolder&) = delete;
        AssetFolder& operator=(const AssetFolder&) = delete;
    };

    void writeText(const fs::path& path, const std::string& text)
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        REQUIRE(repo_scan::readFile(path) == text);
    }

    AssetGUID saveSidecar(const fs::path& assetPath, AssetType type)
    {
        asset::AssetMetadata metadata;
        metadata.guid = AssetGUID::generate();
        metadata.type = type;
        REQUIRE(AssetMetadataSerializer::save(metadata, AssetMetadataSerializer::getMetaPath(assetPath)));
        return metadata.guid;
    }

    // Another program has the file open without sharing it, and closes it while `action` runs.
    void whileHeldForAMoment(const fs::path& path, const std::function<void()>& action)
    {
        std::FILE* held = _fsopen(path.string().c_str(), "rb", _SH_DENYRW);
        REQUIRE(held != nullptr);
        const std::jthread release([held]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            std::fclose(held);
        });
        action();
    }

    // `action` meets an asset the database does not know, whose .vfmeta cannot be read.
    void checkGuidStays(const fs::path& assetPath, AssetType type, const std::function<void()>& action)
    {
        const fs::path sidecar = AssetMetadataSerializer::getMetaPath(assetPath);
        const auto checkDatabase = [&](const AssetGUID& guid)
        {
            const auto known = AssetDatabase::instance().getGUID(assetPath.string());
            CHECK((!known || *known == guid));
        };

        INFO("in use for a moment");
        const AssetGUID guid = saveSidecar(assetPath, type);
        AssetDatabase::instance().clear();
        whileHeldForAMoment(sidecar, action);
        checkDatabase(guid);
        action(); // it can be read again
        checkDatabase(guid);
        const auto metadata = AssetMetadataSerializer::load(sidecar);
        REQUIRE(metadata.has_value());
        CHECK((metadata->guid == guid));

        INFO("then damaged");
        writeText(sidecar, "not json");
        AssetDatabase::instance().clear();
        action();
        CHECK(repo_scan::readFile(sidecar) == "not json");
        CHECK_FALSE(AssetDatabase::instance().getGUID(assetPath.string()).has_value());
    }

    struct DatabaseService
    {
        services::AssetDatabaseServiceImpl service;

        DatabaseService()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            dispatcher.registerQueryHandler<events::project::GetProjectPathQuery>(
                [](const events::project::GetProjectPathQuery&) { return std::nullopt; });
            service.registerEventHandlers();
        }
        ~DatabaseService() { events::EventDispatcher::instance().clear(); }
        DatabaseService(const DatabaseService&) = delete;
        DatabaseService& operator=(const DatabaseService&) = delete;
    };
}

TEST_SUITE("UnreadableVfmeta")
{
    TEST_CASE("VK-1903: a new GUID needs a .vfmeta that is missing or has none")
    {
        const AssetFolder folder("VertexForge_VK1903_MayCreate");
        const fs::path rock = folder.dir / "rock.vfMesh";
        const fs::path sidecar = AssetMetadataSerializer::getMetaPath(rock);
        CHECK(AssetMetadataSerializer::mayCreate(sidecar));

        writeText(sidecar, R"({"guid":"0","fractureData":{"fragmentCount":9}})"); // from before VK-1847
        CHECK_FALSE(AssetMetadataSerializer::load(sidecar).has_value());
        CHECK(AssetMetadataSerializer::mayCreate(sidecar));

        for (const std::string text : {"", "not json", R"({"guid":"00c0ffee00c0ffee")", R"({"guid":12})", "[]"})
        {
            CAPTURE(text);
            writeText(sidecar, text);
            CHECK_FALSE(AssetMetadataSerializer::load(sidecar).has_value());
            CHECK_FALSE(AssetMetadataSerializer::mayCreate(sidecar));
        }

        saveSidecar(rock, AssetType::Mesh);
        whileHeldForAMoment(sidecar, [&]
        {
            CHECK_FALSE(AssetMetadataSerializer::load(sidecar).has_value());
            CHECK_FALSE(AssetMetadataSerializer::mayCreate(sidecar));
        });
        CHECK(AssetMetadataSerializer::load(sidecar).has_value());
    }

    TEST_CASE("VK-1903: a .vfmeta can be read while a save swaps it in")
    {
        const AssetFolder folder("VertexForge_VK1903_ReadDuringSwap");
        const fs::path rock = folder.dir / "rock.vfMesh";
        const fs::path sidecar = AssetMetadataSerializer::getMetaPath(rock);
        const AssetGUID guid = saveSidecar(rock, AssetType::Mesh);

        // The handle that renames a file is still open right after the swap.
        HANDLE renaming = CreateFileW(sidecar.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE((renaming != INVALID_HANDLE_VALUE));
        const auto metadata = AssetMetadataSerializer::load(sidecar);
        CloseHandle(renaming);
        REQUIRE(metadata.has_value());
        CHECK((metadata->guid == guid));

        CHECK(fs::remove(sidecar)); // the read closed its handle
        CHECK_FALSE(fs::exists(sidecar));
    }

    TEST_CASE("VK-1903: a reference to an asset with an unreadable .vfmeta makes no new GUID")
    {
        const AssetFolder folder("VertexForge_VK1903_Ref");
        const fs::path rock = folder.dir / "rock.vfMat";
        writeText(rock, "asset");
        checkGuidStays(rock, AssetType::Material, [&] { asset::AssetRef::fromPath(rock.string()); });

        // Once the file can be read again, the reference works.
        const AssetGUID guid = saveSidecar(rock, AssetType::Material);
        CHECK((asset::AssetRef::fromPath(rock.string()).getGUID() == guid));
    }

    TEST_CASE("VK-1903: the asset database service leaves an unreadable .vfmeta alone")
    {
        const AssetFolder folder("VertexForge_VK1903_Service");
        const DatabaseService service;
        auto& dispatcher = events::EventDispatcher::instance();
        const fs::path rock = folder.dir / "rock.vfMat";
        writeText(rock, "asset");

        SUBCASE("after an import")
        {
            services::ImportResult result;
            result.success = true;
            result.sourcePath = "D:/art/rock.fbx";
            result.outputPath = rock.string();
            result.assetType = AssetType::Material;
            events::resource::ImportCompletedNotification notification;
            notification.results.push_back(result);
            checkGuidStays(rock, AssetType::Material, [&] { dispatcher.publish(notification); });
        }
        SUBCASE("after a save")
        {
            events::resource::AssetSavedNotification notification;
            notification.filePath = rock.string();
            checkGuidStays(rock, AssetType::Material, [&] { dispatcher.publish(notification); });
        }
        SUBCASE("on request")
        {
            events::assetdb::RegisterAssetCommand command;
            command.path = rock.string();
            command.type = AssetType::Material;
            checkGuidStays(rock, AssetType::Material, [&] { dispatcher.execute(command); });
        }
    }

    TEST_CASE("VK-1903: a scene saves beside an unreadable settings .vfmeta and finds its settings")
    {
        const AssetFolder folder("VertexForge_VK1903_Scene");
        const fs::path scenePath = folder.dir / "Level.vfScene";
        const fs::path settings = folder.dir / "Level.vfSettings";
        scene::SceneGraphSystem sceneGraph;
        auto physics = types::PhysicsSettings::createDefault();
        physics.gravityScale = 2.5f;
        sceneGraph.setPhysicsSettings(physics);

        const auto savedReference = [&]
        {
            return nlohmann::json::parse(repo_scan::readFile(scenePath)).at("settingsRef").get<std::string>();
        };
        checkGuidStays(settings, AssetType::Scene, [&]
        {
            CHECK(serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string()));
        });

        // The .vfmeta is damaged now, and nothing knows its GUID: the scene finds its settings by path.
        CHECK_FALSE(AssetGUID::fromString(savedReference()).isValid());
        scene::SceneGraphSystem loaded;
        REQUIRE(serialization::SceneSerialization::loadSceneInto(scenePath.string(), loaded));
        CHECK(loaded.getPhysicsSettings().gravityScale == doctest::Approx(2.5f));

        // A GUID the database knows stays in the scene.
        const AssetGUID guid = AssetGUID::generate();
        AssetDatabase::instance().registerAssetWithGUID(guid, settings.string(), AssetType::Scene);
        CHECK(serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string()));
        CHECK(savedReference() == guid.toString());
    }

    TEST_CASE("VK-1903: a terrain with an unreadable .vfmeta keeps its GUID")
    {
        const AssetFolder folder("VertexForge_VK1903_Terrain");
        const fs::path hills = folder.dir / "hills.vfTerrain";
        writeText(hills, "asset");
        checkGuidStays(hills, AssetType::Terrain, [&]
        {
            services::refreshTerrainSidecar(hills.string(), services::peekOrMintTerrainGuid(hills.string()));
        });
        CHECK_FALSE(services::peekOrMintTerrainGuid(hills.string()).isValid()); // damaged: none is made up

        const AssetGUID guid = AssetGUID::generate();
        AssetDatabase::instance().registerAssetWithGUID(guid, hills.string(), AssetType::Terrain);
        CHECK((services::refreshTerrainSidecar(hills.string()) == guid));
    }

    TEST_CASE("VK-1903: a world with an unreadable .vfmeta saves and keeps its GUID")
    {
        world_test::WorldServiceFixture f("VertexForge_VK1903_World");
        f.createWorld();
        checkGuidStays(f.worldPath(), AssetType::World, [&] { CHECK(f.worldService.saveWorld({})); });
        AssetDatabase::instance().clear();
    }

    TEST_CASE("VK-1903: the editor's own assets keep their GUID")
    {
        const AssetFolder folder("VertexForge_VK1903_Editor");
        const fs::path image = folder.dir / "hills.vfImage";
        writeText(image, "asset");
        checkGuidStays(image, AssetType::Texture,
                       [&] { windows::writeGeneratedTextureMeta(image.string(), "procedural://heightmap"); });

        // Every save made a new one.
        const fs::path profile = folder.dir / "forest.vfScatterProfile";
        checkGuidStays(profile, AssetType::ScatterProfile, [&]
        {
            CHECK(windows::saveScatterProfileAsset(profile.string(), vegetation::ScatterProfile{}));
        });
    }

    TEST_CASE("VK-1903: whoever makes a GUID for a .vfmeta asks mayCreate first")
    {
        // The first writes no .vfmeta for its GUID, the next two only where there is none, and the last gives a
        // copied asset its own GUID.
        const std::vector<std::string> exceptions{"AssetDatabase.cpp", "AssetDatabaseMigrator.cpp",
                                                  "BRDFLUTExporter.cpp", "FileOperationsServiceImpl.cpp"};
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        size_t makers = 0;
        for (const char* module : {"core", "editor", "graphics", "import", "mcp", "plugin", "runtime", "services",
                                   "utilities"})
        {
            for (const auto& entry : fs::recursive_directory_iterator(*root / "VFEngine" / module))
            {
                const fs::path& path = entry.path();
                if (path.extension() != ".cpp" && path.extension() != ".hpp")
                    continue;
                const std::string source = repo_scan::readFile(path);
                if (source.find("AssetMetadataSerializer") == std::string::npos)
                    continue;
                const std::string text = repo_scan::stripComments(source); // a comment may name the calls
                const auto has = [&text](const char* part) { return text.find(part) != std::string::npos; };
                if (!has("AssetMetadataSerializer") ||
                    (!has("AssetGUID::generate()") && !has("guidForNewMeta(") && !has(".registerAsset(")))
                    continue;

                ++makers;
                const bool exempt = std::ranges::find(exceptions, path.filename().string()) != exceptions.end();
                CHECK_MESSAGE((exempt || has("mayCreate(")), path.string());

                // VK-1933: the session may have given the asset a GUID already. guidForNewMeta asks, so nobody else
                // makes one; the last two files of the list need a new one in any case.
                const std::string name = path.filename().string();
                const bool makesNew = name == "AssetDatabase.cpp" || name == "BRDFLUTExporter.cpp" ||
                                      name == "FileOperationsServiceImpl.cpp";
                CHECK_MESSAGE((makesNew || !has("AssetGUID::generate()")), path.string());
            }
        }
        CHECK(makers > exceptions.size());
    }
}
