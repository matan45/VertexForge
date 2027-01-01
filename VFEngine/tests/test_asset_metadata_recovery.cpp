#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataRecovery.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <asset/AssetRef.hpp>
#include <events/EventDispatcher.hpp>
#include <events/asset/AssetDatabaseEvents.hpp>
#include <events/project/ProjectEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <impl/asset/AssetDatabaseServiceImpl.hpp>
#include <print/Log.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <share.h>
#include <string>
#include <vector>

#include "test_junction.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1933: the GUID of an asset lives in its .vfmeta. When that file is damaged, gone or could not be written, the
// asset must keep its GUID all the same, or every reference to it breaks without a word.

namespace
{
    namespace fs = std::filesystem;
    using asset::AssetDatabase;
    using asset::AssetDatabaseEntry;
    using asset::AssetGUID;
    using asset::AssetMetadataSerializer;
    using asset::MetaFileState;
    using resource::AssetType;

    AssetGUID guidOf(uint64_t value)
    {
        return AssetGUID::fromValue(value);
    }

    AssetDatabaseEntry entryOf(uint64_t guid, const std::string& path, AssetType type = AssetType::Mesh)
    {
        AssetDatabaseEntry entry;
        entry.guid = guidOf(guid);
        entry.path = path;
        entry.type = type;
        return entry;
    }

    size_t messagesWith(util::LogLevel level, const std::string& text)
    {
        const std::lock_guard lock(util::imguiConsoleBufferMutex);
        return static_cast<size_t>(std::ranges::count_if(util::imguiConsoleBuffer, [&](const util::LogEntry& entry)
        {
            return entry.level == level && entry.message.find(text) != std::string::npos;
        }));
    }

    size_t errorsWith(const std::string& text)
    {
        return messagesWith(util::LogLevel::Error, text);
    }

    // A project folder on disk with the real service, which hears the same notifications as in the editor.
    struct Project
    {
        fs::path root;
        services::AssetDatabaseServiceImpl service;

        explicit Project(const std::string& name)
            : root(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root);
            AssetDatabase::instance().clear();

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            dispatcher.registerQueryHandler<events::project::GetProjectPathQuery>(
                [this](const events::project::GetProjectPathQuery&) -> std::optional<std::string>
                {
                    return projectFile();
                });
            service.registerEventHandlers();
        }
        ~Project()
        {
            events::EventDispatcher::instance().clear();
            AssetDatabase::instance().clear();
            std::error_code ec;
            fs::remove_all(root, ec);
        }
        Project(const Project&) = delete;
        Project& operator=(const Project&) = delete;

        std::string projectFile() const { return (root / "game.vfproj").string(); }

        void open() const
        {
            events::project::ProjectLoadedNotification notification;
            notification.filePath = projectFile();
            events::EventDispatcher::instance().publish(notification);
        }
        static void close()
        {
            events::EventDispatcher::instance().publish(events::project::ProjectClosedNotification{});
        }
        static events::assetdb::RegenerateMetadataResult regenerate()
        {
            return events::EventDispatcher::instance().execute(events::assetdb::RegenerateMissingMetadataCommand{});
        }

        fs::path addFile(const std::string& name) const
        {
            const fs::path path = root / name;
            fs::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << "asset";
            return path;
        }
        // An asset with a .vfmeta.
        fs::path addAsset(const std::string& name, uint64_t guid, AssetType type = AssetType::Mesh) const
        {
            const fs::path path = addFile(name);
            asset::AssetMetadata metadata;
            metadata.guid = guidOf(guid);
            metadata.type = type;
            metadata.importSourcePath = "D:/art/" + name;
            REQUIRE(AssetMetadataSerializer::save(metadata, AssetMetadataSerializer::getMetaPath(path)));
            return path;
        }
    };

    void writeText(const fs::path& path, const std::string& text)
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        REQUIRE(repo_scan::readFile(path) == text);
    }

    fs::path metaOf(const fs::path& assetPath)
    {
        return AssetMetadataSerializer::getMetaPath(assetPath);
    }

    uint64_t guidOnDisk(const fs::path& assetPath)
    {
        const auto metadata = AssetMetadataSerializer::load(metaOf(assetPath));
        return metadata ? metadata->guid.getValue() : 0;
    }

    uint64_t guidInDatabase(const fs::path& assetPath)
    {
        return AssetDatabase::instance().getGUID(assetPath.string()).value_or(AssetGUID::invalid()).getValue();
    }

    // The asset that references to this GUID lead to.
    fs::path ownerOf(uint64_t guid)
    {
        return AssetDatabase::instance().getPath(guidOf(guid)).value_or("");
    }

    void publishSaved(const fs::path& assetPath)
    {
        events::resource::AssetSavedNotification saved;
        saved.filePath = assetPath.string();
        events::EventDispatcher::instance().publish(saved);
    }

    void publishImported(const fs::path& output, AssetType type)
    {
        services::ImportResult result;
        result.success = true;
        result.outputPath = output.string();
        result.assetType = type;
        events::resource::ImportCompletedNotification imported;
        imported.results.push_back(result);
        events::EventDispatcher::instance().publish(imported);
    }

    uint64_t registerWithCommand(const fs::path& assetPath, AssetType type)
    {
        events::assetdb::RegisterAssetCommand command;
        command.path = assetPath.string();
        command.type = type;
        return events::EventDispatcher::instance().execute(command).getValue();
    }

    std::vector<events::assetdb::AssetEntryData> assetsOfType(AssetType type)
    {
        events::assetdb::GetAssetsByTypeQuery query;
        query.type = type;
        return events::EventDispatcher::instance().query(query);
    }

    // Windows opens a path of more than 260 characters only with the prefix, so the scan of the project stops there.
    class TooDeepFolder
    {
    public:
        explicit TooDeepFolder(const fs::path& parent)
            : top(L"\\\\?\\" + fs::path(parent).make_preferred().wstring() + L"\\" + std::wstring(120, L'm'))
        {
            fs::create_directories(top / std::wstring(120, L'm') / std::wstring(120, L'm'));
        }
        ~TooDeepFolder() { remove(); }
        TooDeepFolder(const TooDeepFolder&) = delete;
        TooDeepFolder& operator=(const TooDeepFolder&) = delete;

        void remove() const
        {
            std::error_code ec;
            fs::remove_all(top, ec);
        }

    private:
        fs::path top;
    };


    // Readable, but no save can replace it.
    class HeldForReading
    {
    public:
        explicit HeldForReading(const fs::path& path)
            : file(_fsopen(path.string().c_str(), "rb", _SH_DENYWR))
        {
            REQUIRE(file != nullptr);
        }
        ~HeldForReading() { std::fclose(file); }
        HeldForReading(const HeldForReading&) = delete;
        HeldForReading& operator=(const HeldForReading&) = delete;

    private:
        std::FILE* file;
    };
}

TEST_SUITE("AssetMetadataRecovery")
{
    TEST_CASE("VK-1933: read() tells what is wrong with a .vfmeta")
    {
        const Project project("VertexForge_VK1933_Read");
        const fs::path meta = project.root / "rock.vfMesh.vfmeta";
        CHECK(AssetMetadataSerializer::read(meta).state == MetaFileState::Missing);

        const auto stateOf = [&meta](const std::string& text)
        {
            writeText(meta, text);
            return AssetMetadataSerializer::read(meta);
        };
        CHECK(stateOf(R"({"guid":"00000000000000a1","type":"Mesh"})").state == MetaFileState::Readable);

        const auto noGuid = stateOf(R"({"guid":"0","type":"Mesh","importSource":"rock.fbx"})");
        CHECK(noGuid.state == MetaFileState::NoGuid);
        REQUIRE(noGuid.metadata.has_value());
        CHECK(noGuid.metadata->importSourcePath == "rock.fbx");
        CHECK(stateOf("{}").state == MetaFileState::NoGuid);

        CHECK(stateOf("").state == MetaFileState::Damaged);
        CHECK(stateOf("[]").state == MetaFileState::Damaged);
        CHECK(stateOf(R"({"guid":12})").state == MetaFileState::Damaged);

        const auto cut = stateOf("{\r\n  \"formatVersion\": 4,\r\n  \"guid\" : \"00000000000000a1\",\r\n  \"imp");
        CHECK(cut.state == MetaFileState::Damaged);
        REQUIRE(cut.guidInText.has_value());
        CHECK((*cut.guidInText == guidOf(0xa1)));

        // Cut inside the GUID, or two different ones left by a merge: no guess.
        CHECK_FALSE(stateOf(R"({"guid":"00000000000000a)").guidInText.has_value());
        CHECK_FALSE(stateOf("<<<<\n\"guid\":\"00000000000000a1\"\n====\n\"guid\":\"00000000000000a2\"\n>>>>")
                        .guidInText.has_value());
        const auto sameTwice = stateOf("<<<<\n\"guid\":\"00000000000000a1\"\n====\n\"guid\":\"00000000000000a1\"\n>>>>");
        REQUIRE(sameTwice.guidInText.has_value());
        CHECK((*sameTwice.guidInText == guidOf(0xa1)));

        std::FILE* held = _fsopen(meta.string().c_str(), "rb", _SH_DENYRW);
        REQUIRE(held != nullptr);
        CHECK(AssetMetadataSerializer::read(meta).state == MetaFileState::InUse);
        std::fclose(held);
    }

    TEST_CASE("VK-1933: which GUID an asset without a readable .vfmeta gets")
    {
        const std::vector<AssetDatabaseEntry> known{entryOf(0x1, "C:/game/known.vfMesh")};
        const std::vector<AssetDatabaseEntry> index{entryOf(0xa, "C:/game/Rock.vfMesh"),
                                                    entryOf(0x1, "C:/game/moved.vfMesh"),
                                                    entryOf(0xb, "C:/game/twin.vfMesh")};
        const auto planFor = [&](const std::vector<asset::MetaRecoveryCandidate>& candidates)
        {
            return asset::planMetaRecovery(known, index, candidates);
        };

        SUBCASE("a missing file: the one of the index")
        {
            const auto plan = planFor({{"C:/game/Rock.vfMesh", MetaFileState::Missing, std::nullopt}});
            REQUIRE(plan.recovered.size() == 1);
            CHECK((plan.recovered[0].entry.guid == guidOf(0xa)));
            CHECK(plan.recovered[0].state == MetaFileState::Missing);
            CHECK(plan.recovered[0].entry.type == AssetType::Mesh);
            CHECK(plan.lost.empty());
        }
        SUBCASE("the path may be written in another case and with other separators")
        {
            const auto plan = planFor({{"C:\\GAME\\rock.vfmesh", MetaFileState::Damaged, std::nullopt}});
            REQUIRE(plan.recovered.size() == 1);
            CHECK((plan.recovered[0].entry.guid == guidOf(0xa)));
            CHECK(plan.recovered[0].entry.path == "C:\\GAME\\rock.vfmesh");
        }
        SUBCASE("the text of the damaged file beats the index")
        {
            const auto plan = planFor({{"C:/game/Rock.vfMesh", MetaFileState::Damaged, guidOf(0xc)}});
            REQUIRE(plan.recovered.size() == 1);
            CHECK((plan.recovered[0].entry.guid == guidOf(0xc)));
        }
        SUBCASE("unless another asset has that GUID now")
        {
            const auto plan = planFor({{"C:/game/Rock.vfMesh", MetaFileState::Damaged, guidOf(0x1)}});
            REQUIRE(plan.recovered.size() == 1);
            CHECK((plan.recovered[0].entry.guid == guidOf(0xa)));
        }
        SUBCASE("never one that a readable .vfmeta holds")
        {
            const auto plan = planFor({{"C:/game/moved.vfMesh", MetaFileState::Damaged, std::nullopt}});
            CHECK(plan.recovered.empty());
            REQUIRE(plan.lost.size() == 1);
            CHECK(plan.lost[0].assetPath == "C:/game/moved.vfMesh");
        }
        SUBCASE("never one that two of them would get")
        {
            const auto plan = planFor({{"C:/game/Rock.vfMesh", MetaFileState::Damaged, guidOf(0xb)},
                                       {"C:/game/twin.vfMesh", MetaFileState::Damaged, std::nullopt}});
            CHECK(plan.recovered.empty());
            CHECK(plan.lost.size() == 2);
        }
        SUBCASE("nobody knows it: a damaged file is lost, a missing one is just a new asset")
        {
            const auto plan = planFor({{"C:/game/new.vfMesh", MetaFileState::Missing, std::nullopt},
                                       {"C:/game/old.vfMesh", MetaFileState::NoGuid, std::nullopt},
                                       {"C:/game/cut.vfMesh", MetaFileState::InUse, std::nullopt}});
            CHECK(plan.recovered.empty());
            REQUIRE(plan.lost.size() == 1);
            CHECK(plan.lost[0].assetPath == "C:/game/cut.vfMesh");
        }
    }

    TEST_CASE("VK-1933: opening a project gives an asset its GUID back")
    {
        const Project project("VertexForge_VK1933_Open");
        const fs::path rock = project.addAsset("props/rock.vfMesh", 0xa1);
        const fs::path wood = project.addAsset("props/wood.vfMat", 0xa2, AssetType::Material);
        project.open();
        Project::close();

        SUBCASE("the .vfmeta is gone: it is written again")
        {
            fs::remove(metaOf(rock));
            project.open();
            CHECK(guidInDatabase(rock) == 0xa1);
            const auto metadata = AssetMetadataSerializer::load(metaOf(rock));
            REQUIRE(metadata.has_value());
            CHECK((metadata->guid == guidOf(0xa1)));
            CHECK(metadata->type == AssetType::Mesh);
            CHECK(metadata->importSourcePath == "D:/art/props/rock.vfMesh");
        }
        SUBCASE("every .vfmeta is gone: no asset gets a new GUID")
        {
            fs::remove(metaOf(rock));
            fs::remove(metaOf(wood));
            project.open();
            CHECK(guidOnDisk(rock) == 0xa1);
            CHECK(guidOnDisk(wood) == 0xa2);
        }
        SUBCASE("it is damaged: known for the session, reported, and left as it is")
        {
            const size_t before = errorsWith("rock.vfMesh.vfmeta' is damaged. The asset keeps its ID");
            writeText(metaOf(rock), "not json");
            for (int session = 0; session < 2; ++session)
            {
                project.open();
                CHECK(guidInDatabase(rock) == 0xa1);
                CHECK(repo_scan::readFile(metaOf(rock)) == "not json");
                Project::close();
            }
            CHECK(errorsWith("rock.vfMesh.vfmeta' is damaged. The asset keeps its ID") == before + 2);
        }
        SUBCASE("it is damaged and the index is gone too: reported")
        {
            const size_t before = errorsWith("rock.vfMesh.vfmeta' is damaged, and the ID");
            writeText(metaOf(rock), "not json");
            fs::remove(project.root / "assetdb.json");
            project.open();
            CHECK(guidInDatabase(rock) == 0);
            CHECK(repo_scan::readFile(metaOf(rock)) == "not json");
            CHECK(errorsWith("rock.vfMesh.vfmeta' is damaged, and the ID") == before + 1);
        }
        SUBCASE("a rebuild in the session keeps it as well")
        {
            writeText(metaOf(rock), "not json");
            project.open();
            fs::remove(project.root / "assetdb.json");
            CHECK(events::EventDispatcher::instance().execute(events::assetdb::RebuildDatabaseCommand{}));
            CHECK(guidInDatabase(rock) == 0xa1);
        }
        SUBCASE("an asset that is gone does not come back")
        {
            fs::remove(rock);
            fs::remove(metaOf(rock));
            project.open();
            CHECK(guidInDatabase(rock) == 0);
            CHECK_FALSE(fs::exists(metaOf(rock)));
        }
        SUBCASE("a file that was in use when the project opened")
        {
            std::FILE* held = _fsopen(metaOf(rock).string().c_str(), "rb", _SH_DENYRW);
            REQUIRE(held != nullptr);
            project.open();
            std::fclose(held);
            CHECK(guidInDatabase(rock) == 0xa1);
            CHECK(guidOnDisk(rock) == 0xa1);
        }
    }

    TEST_CASE("VK-1933: a scan that stops early leaves the index alone")
    {
        const Project project("VertexForge_VK1933_Stopped");
        const fs::path rock = project.addAsset("a_rock.vfMesh", 0xa1);
        const fs::path wood = project.addAsset("z_wood.vfMat", 0xa2, AssetType::Material);
        project.open();
        Project::close();
        fs::remove(metaOf(rock)); // only the index knows its GUID now
        const std::string index = repo_scan::readFile(project.root / "assetdb.json");
        const std::string message = "Only a part of the project could be scanned";
        const size_t before = errorsWith(message);

        const TooDeepFolder deep(project.root);
        project.open();
        REQUIRE(errorsWith(message) == before + 1);
        CHECK(errorsWith(std::string(120, 'm') + "': ") > 0); // names the folder
        const auto refused = Project::regenerate();
        CHECK(refused.failures.size() == 1);
        CHECK(refused.metaFilesCreated == 0);
        CHECK(guidInDatabase(rock) == 0xa1); // VK-1976: else the next reference to it would give it a new one
        CHECK(asset::AssetRef::fromPath(rock.string()).getGUID().getValue() == 0xa1);
        CHECK_FALSE(fs::exists(metaOf(rock)));

        SUBCASE("until the project is opened again")
        {
            Project::close();
            CHECK(repo_scan::readFile(project.root / "assetdb.json") == index);
            deep.remove();
            project.open();
        }
        SUBCASE("until Regenerate Metadata can scan it all")
        {
            deep.remove();
            CHECK(Project::regenerate().failures.empty());
        }
        CHECK(guidInDatabase(rock) == 0xa1);
        CHECK(guidOnDisk(rock) == 0xa1);
        CHECK(guidInDatabase(wood) == 0xa2);
        CHECK(AssetDatabase::readIndex(project.root.string()).size() == 2);
    }

    TEST_CASE("a scan that stops early leaves the dependencies in the .vfmeta files alone")
    {
        const Project project("VertexForge_VK1933_StoppedDependencies");
        const fs::path floor = project.addAsset("a_floor.vfMat", 0xa1, AssetType::Material);
        project.addAsset("b_bark.vfImage", 0xa2, AssetType::Texture);
        project.addAsset("z_wood.vfImage", 0xa3, AssetType::Texture); // not reached
        writeText(floor, "{\"albedoTextureRef\": \"" + guidOf(0xa2).toString() + "\", \"normalTextureRef\": \"" +
                             guidOf(0xa3).toString() + "\"}");
        project.open();
        Project::close();
        const std::string meta = repo_scan::readFile(metaOf(floor));
        REQUIRE(AssetMetadataSerializer::load(metaOf(floor))->dependencies.size() == 2);

        const TooDeepFolder deep(project.root);
        project.open();
        REQUIRE(ownerOf(0xa3).empty());
        CHECK(repo_scan::readFile(metaOf(floor)) == meta);
        CHECK(AssetDatabase::instance().getDependents(guidOf(0xa2)).size() == 1); // Find References still works

        // VK-1976: nor does a later scan of the one asset.
        publishSaved(floor);
        CHECK(repo_scan::readFile(metaOf(floor)) == meta);

        deep.remove();
        project.open();
        writeText(floor, "{\"albedoTextureRef\": \"" + guidOf(0xa2).toString() + "\"}");
        publishSaved(floor);
        CHECK(AssetMetadataSerializer::load(metaOf(floor))->dependencies.size() == 1);
    }

    TEST_CASE("VK-1976: a container that cannot be read keeps its dependencies")
    {
        const Project project("VertexForge_VK1976_UnreadableContainer");
        const fs::path floor = project.addAsset("floor.vfMat", 0xa1, AssetType::Material);
        project.addAsset("bark.vfImage", 0xa2, AssetType::Texture);
        writeText(floor, "{\"albedoTextureRef\": \"" + guidOf(0xa2).toString() + "\"}");
        project.open();
        REQUIRE(AssetDatabase::instance().getDependents(guidOf(0xa2)).size() == 1);

        writeText(floor, "{\"albedoTextureRef\": \""); // a write that was cut off
        publishSaved(floor);
        CHECK(AssetDatabase::instance().getDependents(guidOf(0xa2)).size() == 1);
        CHECK(AssetMetadataSerializer::load(metaOf(floor))->dependencies.size() == 1);
    }

    TEST_CASE("VK-1988: a .vfmeta whose asset is gone")
    {
        const Project project("VertexForge_VK1988_Orphan");
        const std::string text = ".vfmeta files whose asset is not there: ";
        const size_t warnings = messagesWith(util::LogLevel::Warning, text);
        const fs::path stone = project.addAsset("stone.vfMat", 0xa1, AssetType::Material);
        const fs::path rock = project.addAsset("m/rock.vfMat", 0xa2, AssetType::Material);
        writeText(stone, "{}");
        fs::remove(rock);
        const std::string meta = repo_scan::readFile(metaOf(rock));
        const size_t errors = errorsWith("rock.vfMat");
        auto& dispatcher = events::EventDispatcher::instance();

        SUBCASE("is not registered, and one warning names it")
        {
            project.open();
            CHECK(AssetDatabase::instance().getAssetCount() == 1);
            CHECK(ownerOf(0xa2).empty());
            CHECK(messagesWith(util::LogLevel::Warning, text + "m/rock.vfMat.vfmeta. Bring") == 1);
            CHECK(messagesWith(util::LogLevel::Warning, text) == warnings + 1);
            CHECK(errorsWith("rock.vfMat") == errors); // the scan does not try to read it
            CHECK(dispatcher.query(events::assetdb::GetAllAssetsQuery{}).size() == 1);
            CHECK(assetsOfType(AssetType::Material).size() == 1);
            CHECK(repo_scan::readFile(metaOf(rock)) == meta);
        }
        SUBCASE("twelve of them give one warning")
        {
            for (int i = 10; i < 21; ++i)
                fs::remove(project.addAsset("z" + std::to_string(i) + ".vfMesh", 0xb0 + static_cast<uint64_t>(i)));
            project.open();
            CHECK(messagesWith(util::LogLevel::Warning, text) == warnings + 1);
            CHECK(messagesWith(util::LogLevel::Warning, "z18.vfMesh.vfmeta and 2 more.") == 1);
        }
        SUBCASE("has its GUID again when the asset comes back")
        {
            project.open();
            writeText(rock, "{}");
            project.open();
            CHECK(guidInDatabase(rock) == 0xa2);
            CHECK(messagesWith(util::LogLevel::Warning, text) == warnings + 1); // from the first open
        }
        SUBCASE("is found by a reference in the session in which the asset comes back")
        {
            project.open();
            writeText(rock, "{}");
            CHECK(asset::AssetRef::fromPath(rock.string()).getGUID().getValue() == 0xa2);
            CHECK(dispatcher.query(events::assetdb::GetAllAssetsQuery{}).size() == 2);
        }
        SUBCASE("keeps its GUID from being given to another asset")
        {
            const fs::path twin = project.addFile("twin.vfMesh");
            writeText(project.root / "assetdb.json",
                      R"({"version":2,"assets":{"00000000000000a2":{"path":"twin.vfMesh","type":"Mesh"}}})");
            project.open();
            CHECK(guidInDatabase(twin) == 0);
            CHECK_FALSE(fs::exists(metaOf(twin)));
        }
    }

    TEST_CASE("VK-1988: the lists leave out an asset whose file was deleted outside the editor")
    {
        const Project project("VertexForge_VK1988_Listing");
        const fs::path rock = project.addAsset("rock.vfMesh", 0xa1);
        project.addAsset("wood.vfMesh", 0xa2);
        project.open();
        auto& dispatcher = events::EventDispatcher::instance();
        REQUIRE(dispatcher.query(events::assetdb::GetAllAssetsQuery{}).size() == 2);

        fs::remove(rock);
        CHECK(dispatcher.query(events::assetdb::GetAllAssetsQuery{}).size() == 1);
        const auto meshes = assetsOfType(AssetType::Mesh);
        REQUIRE(meshes.size() == 1);
        CHECK((meshes[0].guid == guidOf(0xa2)));
    }

    TEST_CASE("VK-1976: an editor that writes an asset keeps what its .vfmeta says")
    {
        const Project project("VertexForge_VK1976_Refresh");
        const fs::path rock = project.addAsset("rock.vfMesh", 0xa1);
        auto& db = AssetDatabase::instance();

        SUBCASE("everything but the type, the source and the time")
        {
            auto metadata = AssetMetadataSerializer::load(metaOf(rock)).value();
            metadata.type = AssetType::COUNT;
            metadata.pluginTypeId = "stones";
            metadata.importOptions["scale"] = 2.0f;
            metadata.dependencies = {guidOf(0xa2)};
            metadata.fractureData = asset::FractureMetadata{};
            metadata.fractureData->fragmentCount = 7;
            REQUIRE(AssetMetadataSerializer::save(metadata, metaOf(rock)));
            project.open();

            CHECK((asset::refreshAssetMeta(rock.string(), AssetType::Mesh, "editor://rock", guidOf(0xff)) == guidOf(0xa1)));
            const auto refreshed = AssetMetadataSerializer::load(metaOf(rock)).value();
            CHECK((refreshed.guid == guidOf(0xa1)));
            CHECK(refreshed.type == AssetType::Mesh);
            CHECK(refreshed.importSourcePath == "editor://rock");
            CHECK_FALSE(refreshed.importTimestamp.empty());
            CHECK(refreshed.pluginTypeId == "stones");
            CHECK(refreshed.importOptions.size() == 1);
            CHECK(refreshed.dependencies.size() == 1);
            REQUIRE(refreshed.fractureData.has_value());
            CHECK(refreshed.fractureData->fragmentCount == 7);
            CHECK(db.getEntry(guidOf(0xa1))->pluginTypeId == "stones");
        }
        SUBCASE("a new asset gets the GUID that was made for it, or one of its own")
        {
            project.open();
            const fs::path wood = project.addFile("wood.vfMesh");
            const fs::path bark = project.addFile("bark.vfMesh");
            CHECK((asset::refreshAssetMeta(wood.string(), AssetType::Mesh, "", guidOf(0xff)) == guidOf(0xff)));
            CHECK(guidOnDisk(wood) == 0xff);
            CHECK(guidInDatabase(wood) == 0xff);
            const AssetGUID own = asset::refreshAssetMeta(bark.string(), AssetType::Mesh, "");
            CHECK(own.isValid());
            CHECK(guidOnDisk(bark) == own.getValue());
            CHECK((asset::refreshAssetMeta(bark.string(), AssetType::Mesh, "") == own));
        }
        SUBCASE("a .vfmeta that cannot be read stays")
        {
            project.open();
            writeText(metaOf(rock), "<<<<");
            CHECK((asset::refreshAssetMeta(rock.string(), AssetType::Mesh, "") == guidOf(0xa1)));
            CHECK(repo_scan::readFile(metaOf(rock)) == "<<<<");
        }
        SUBCASE("a copy made in Explorer does not take the GUID")
        {
            project.open();
            const fs::path twin = project.addAsset("twin.vfMesh", 0xa1);
            asset::refreshAssetMeta(twin.string(), AssetType::Mesh, "");
            CHECK(ownerOf(0xa1) == rock);
        }
        SUBCASE("a .vfmeta that cannot be written is written later")
        {
            project.open();
            const fs::path wood = project.addFile("wood.vfMesh");
            writeText(metaOf(wood), R"({"guid":"0"})");
            AssetGUID guid;
            {
                const HeldForReading held(metaOf(wood));
                guid = asset::refreshAssetMeta(wood.string(), AssetType::Mesh, "");
            }
            CHECK(guid.isValid());
            CHECK(guidInDatabase(wood) == guid.getValue());
            events::EventDispatcher::instance().publish(events::scene::SceneSavedNotification{});
            CHECK(guidOnDisk(wood) == guid.getValue());
        }
    }

    TEST_CASE("VK-1933: the index still fits after the project folder was renamed")
    {
        const Project project("VertexForge_VK1933_Renamed");
        const fs::path before = project.root / "before";
        const fs::path after = project.root / "after";
        project.addAsset("before/rock.vfMesh", 0xa1);
        auto& db = AssetDatabase::instance();
        REQUIRE(db.rebuildFromMetaFiles(before.string()));
        REQUIRE(db.saveIndex(before.string()));
        fs::remove(metaOf(before / "rock.vfMesh"));
        fs::rename(before, after);

        const auto index = AssetDatabase::readIndex(after.string());
        REQUIRE(index.size() == 1);
        CHECK(fs::path(index[0].path) == after / "rock.vfMesh");
        CHECK((index[0].guid == guidOf(0xa1)));
    }

    TEST_CASE("VK-1933: readIndex takes nothing doubtful")
    {
        const Project project("VertexForge_VK1933_Index");
        const fs::path file = project.root / "assetdb.json";
        CHECK(AssetDatabase::readIndex(project.root.string()).empty());
        writeText(file, "{\"assets\": {\"00000");
        CHECK(AssetDatabase::readIndex(project.root.string()).empty());

        // Two GUIDs for one file, in two spellings. The absolute path is the form of version 1.
        const std::string absolute = (project.root / "wood.vfMat").generic_string();
        writeText(file, R"({"version":1,"assets":{
            "00000000000000a1":{"path":"rock.vfMesh","type":"Mesh"},
            "00000000000000a2":{"path":"Rock.vfMesh","type":"Mesh"},
            "00000000000000a3":{"path":")" + absolute + R"(","type":"Material","pluginTypeId":"x"}}})");
        const auto index = AssetDatabase::readIndex(project.root.string());
        REQUIRE(index.size() == 1);
        CHECK((index[0].guid == guidOf(0xa3)));
        CHECK(index[0].path == absolute);
        CHECK(index[0].type == AssetType::Material);
        CHECK(index[0].pluginTypeId == "x");
    }

    TEST_CASE("VK-1933: a .vfmeta that cannot be written is reported once, kept in the index and written later")
    {
        const Project project("VertexForge_VK1933_Unsaved");
        project.open();
        const fs::path rock = project.addFile("rock.vfMat");
        writeText(metaOf(rock), R"({"guid":"0","importSource":"rock.fbx"})"); // readable, without a GUID
        auto& dispatcher = events::EventDispatcher::instance();
        const std::string message = "rock.vfMat' could not be written";
        const size_t before = errorsWith(message);

        uint64_t guid = 0;
        {
            const HeldForReading held(metaOf(rock));
            guid = asset::AssetRef::fromPath(rock.string()).getGUID().getValue();
            REQUIRE(guid != 0);
            dispatcher.publish(events::scene::SceneSavedNotification{});
            CHECK(errorsWith(message) == before + 1);
            CHECK(guidOnDisk(rock) == 0);

            const auto index = AssetDatabase::readIndex(project.root.string());
            REQUIRE(index.size() == 1);
            CHECK(index[0].guid.getValue() == guid);

            dispatcher.publish(events::scene::SceneSavedNotification{});
            CHECK(errorsWith(message) == before + 1);
        }

        dispatcher.publish(events::scene::SceneSavedNotification{});
        CHECK(guidOnDisk(rock) == guid);
        CHECK(guidInDatabase(rock) == guid);
        CHECK(AssetMetadataSerializer::load(metaOf(rock))->importSourcePath == "rock.fbx");
        CHECK(AssetDatabase::instance().getAssetsWithoutSavedMeta().empty());
    }

    TEST_CASE("VK-1933: after a crash the next session finds the GUID of a .vfmeta that could not be written")
    {
        const Project project("VertexForge_VK1933_Crash");
        project.open();
        const fs::path rock = project.addFile("rock.vfMat");
        writeText(metaOf(rock), R"({"guid":"0"})");
        uint64_t guid = 0;
        {
            const HeldForReading held(metaOf(rock));
            events::resource::AssetSavedNotification saved;
            saved.filePath = rock.string();
            events::EventDispatcher::instance().publish(saved);
            guid = guidInDatabase(rock);
            REQUIRE(guid != 0);
        }
        AssetDatabase::instance().clear(); // no ProjectClosedNotification
        project.open();
        CHECK(guidInDatabase(rock) == guid);
    }

    TEST_CASE("VK-1930: a reference to an asset that is not there writes no .vfmeta")
    {
        const Project project("VertexForge_VK1933_NotThere");
        project.open();
        const fs::path rock = project.root / "rock.vfMat";
        const uint64_t guid = asset::AssetRef::fromPath(rock.string()).getGUID().getValue();
        REQUIRE(guid != 0);
        CHECK_FALSE(fs::exists(metaOf(rock)));
        events::EventDispatcher::instance().publish(events::scene::SceneSavedNotification{});
        CHECK_FALSE(fs::exists(metaOf(rock)));

        events::resource::AssetSavedNotification saved;
        saved.filePath = rock.string();
        SUBCASE("it is written once the asset is there")
        {
            project.addFile("rock.vfMat");
            events::EventDispatcher::instance().publish(saved);
            CHECK(guidOnDisk(rock) == guid);
        }
        SUBCASE("an asset that comes back with a .vfmeta keeps its own GUID")
        {
            project.addAsset("rock.vfMat", 0xa1, AssetType::Material);
            events::EventDispatcher::instance().publish(saved);
            CHECK(guidOnDisk(rock) == 0xa1);
            CHECK(guidInDatabase(rock) == 0xa1);
            CHECK_FALSE(AssetDatabase::instance().getEntry(guidOf(guid)).has_value());
        }
    }

    TEST_CASE("VK-1933: a new .vfmeta holds the GUID the session already gave out")
    {
        const Project project("VertexForge_VK1933_NewMeta");
        const fs::path rock = project.root / "Rock.vfMesh";
        auto& db = AssetDatabase::instance();
        const AssetGUID guid = db.registerAsset(rock.string(), AssetType::Mesh);
        CHECK((db.guidForNewMeta(rock.string()) == guid));
        CHECK((db.guidForNewMeta((project.root / "rock.vfmesh").string()) == guid));

        const AssetGUID fresh = db.guidForNewMeta((project.root / "wood.vfMat").string());
        CHECK(fresh.isValid());
        CHECK((fresh != guid));
    }

    TEST_CASE("VK-1933: registering an asset keeps the rest of its .vfmeta")
    {
        const Project project("VertexForge_VK1933_Register");
        const fs::path rock = project.addFile("rock.vfMesh");
        asset::AssetMetadata metadata;
        metadata.guid = guidOf(0xa1);
        metadata.type = AssetType::Mesh;
        metadata.importOptions["scale"] = 2.0f;
        metadata.dependencies = {guidOf(0xa2)};
        metadata.fractureData.emplace().fragmentCount = 9;
        REQUIRE(AssetMetadataSerializer::save(metadata, metaOf(rock)));

        events::assetdb::RegisterAssetCommand command;
        command.path = rock.string();
        command.type = AssetType::Mesh;
        command.importSource = "road";
        CHECK((events::EventDispatcher::instance().execute(command) == guidOf(0xa1)));

        const auto after = AssetMetadataSerializer::load(metaOf(rock));
        REQUIRE(after.has_value());
        CHECK(after->importSourcePath == "road");
        CHECK(after->importOptions.contains("scale"));
        CHECK(after->dependencies.size() == 1);
        REQUIRE(after->fractureData.has_value());
        CHECK(after->fractureData->fragmentCount == 9);
    }

    TEST_CASE("VK-1933: Regenerate Metadata repairs what the project still knows")
    {
        const Project project("VertexForge_VK1933_Repair");
        const fs::path rock = project.addAsset("props/rock.vfMesh", 0xa1);
        project.open();

        SUBCASE("a damaged file of a known asset, after a backup")
        {
            writeText(metaOf(rock), "not json");
            const auto result = Project::regenerate();
            CHECK(result.metaFilesRepaired == 1);
            CHECK(result.metaFilesCreated == 0);
            CHECK(result.assetsRegistered == 0);
            CHECK(result.failures.empty());
            const auto metadata = AssetMetadataSerializer::load(metaOf(rock));
            REQUIRE(metadata.has_value());
            CHECK((metadata->guid == guidOf(0xa1)));
            CHECK(metadata->type == AssetType::Mesh);
            CHECK(metadata->importSourcePath == "D:/art/props/rock.vfMesh");
            CHECK(repo_scan::readFile(project.root / ".vertexforge/damaged-meta/props/rock.vfMesh.vfmeta.damaged") ==
                  "not json");

            const auto again = Project::regenerate();
            CHECK(again.metaFilesRepaired == 0);
            CHECK(again.failures.empty());
        }
        SUBCASE("a damaged file that still names its GUID")
        {
            const fs::path wood = project.addFile("wood.vfMat");
            writeText(metaOf(wood), "{\"guid\": \"00000000000000a2\", \"type\": \"Mat");
            const auto result = Project::regenerate();
            CHECK(result.metaFilesRepaired == 1);
            CHECK(result.assetsRegistered == 1);
            CHECK(guidOnDisk(wood) == 0xa2);
            CHECK(guidInDatabase(wood) == 0xa2);
        }
        SUBCASE("not a damaged file with a GUID that nobody knows, or that another asset has")
        {
            const std::string stolen = "{\"guid\": \"00000000000000a1\", \"type\": \"Mat";
            const fs::path wood = project.addFile("wood.vfMat");
            const fs::path bark = project.addFile("bark.vfMat");
            writeText(metaOf(wood), "not json");
            writeText(metaOf(bark), stolen);
            const auto result = Project::regenerate();
            CHECK(result.metaFilesRepaired == 0);
            CHECK(result.failures.size() == 2);
            CHECK(repo_scan::readFile(metaOf(wood)) == "not json");
            CHECK(repo_scan::readFile(metaOf(bark)) == stolen);
        }
        SUBCASE("a file without a GUID gets one and keeps the rest")
        {
            const fs::path old = project.addFile("old_fractured.vfMesh");
            writeText(metaOf(old), R"({"guid":"0","type":"Mesh","fractureData":{"fragmentCount":9}})");
            const auto result = Project::regenerate();
            CHECK(result.metaFilesRepaired == 1);
            CHECK(result.assetsRegistered == 1);
            const auto metadata = AssetMetadataSerializer::load(metaOf(old));
            REQUIRE(metadata.has_value());
            CHECK(metadata->guid.getValue() == guidInDatabase(old));
            REQUIRE(metadata->fractureData.has_value());
            CHECK(metadata->fractureData->fragmentCount == 9);
        }
        SUBCASE("a file that another program has open is only reported")
        {
            const std::string text = repo_scan::readFile(metaOf(rock));
            std::FILE* held = _fsopen(metaOf(rock).string().c_str(), "rb", _SH_DENYRW);
            REQUIRE(held != nullptr);
            const auto result = Project::regenerate();
            std::fclose(held);
            CHECK(result.metaFilesRepaired == 0);
            CHECK(result.failures.size() == 1);
            CHECK(repo_scan::readFile(metaOf(rock)) == text);
        }
    }

    TEST_CASE("VK-1933: Regenerate Metadata takes the GUID of a .vfmeta that is readable again")
    {
        const Project project("VertexForge_VK1933_Restored");
        const fs::path rock = project.addAsset("rock.vfMesh", 0xb7);
        project.open();
        Project::close();
        writeText(metaOf(rock), "<<<<<<< a merge conflict");
        project.open();
        REQUIRE(guidInDatabase(rock) == 0xb7); // from the index
        project.addAsset("rock.vfMesh", 0xa1); // from version control

        SUBCASE("nobody else has it")
        {
            const auto result = Project::regenerate();
            CHECK(result.failures.empty());
            CHECK(guidInDatabase(rock) == 0xa1);
            CHECK(ownerOf(0xa1) == rock);
            CHECK(ownerOf(0xb7).empty());
            CHECK(AssetDatabase::readIndex(project.root.string()).size() == 1);
        }
        SUBCASE("unless another asset has it")
        {
            const fs::path wood = project.addAsset("wood.vfMesh", 0xa1);
            publishSaved(wood);
            const auto result = Project::regenerate();
            REQUIRE(result.failures.size() == 1);
            CHECK(result.failures[0].find("have the same ID") != std::string::npos);
            CHECK(ownerOf(0xa1) == wood);
            CHECK(guidInDatabase(rock) == 0xb7);
        }
        CHECK(guidOnDisk(rock) == 0xa1);
    }

    // The asset that was used last took the GUID over, and every reference to the original led to the copy.
    TEST_CASE("a copy made outside the editor leaves the GUID to its original")
    {
        const Project project("VertexForge_VK1933_Twin");
        const fs::path rock = project.addAsset("rock.vfMat", 0xa1, AssetType::Material);
        project.open();
        const fs::path twin = project.addAsset("twin.vfMat", 0xa1, AssetType::Material);
        const std::string message = "twin.vfMat' has the same ID as '" + rock.generic_string() + "'";
        const size_t before = errorsWith(message);

        void (*use)(const fs::path&) = nullptr;
        // fromPath() may run in a DLL, whose log the user does not see: it only notes the pair.
        SUBCASE("a scene that is saved refers to it")
        {
            use = [](const fs::path& path)
            {
                CHECK(asset::AssetRef::fromPath(path.string()).isValid());
                events::EventDispatcher::instance().publish(events::scene::SceneSavedNotification{});
            };
        }
        SUBCASE("a scene that is loaded refers to it")
        {
            use = [](const fs::path& path)
            {
                CHECK(asset::AssetRef::fromPath(path.string()).isValid());
                events::EventDispatcher::instance().publish(events::scene::SceneLoadedNotification{});
            };
        }
        SUBCASE("it is saved") { use = publishSaved; }
        SUBCASE("it is imported")
        {
            use = [](const fs::path& path) { publishImported(path, AssetType::Material); };
        }
        SUBCASE("it is registered")
        {
            use = [](const fs::path& path) { CHECK(registerWithCommand(path, AssetType::Material) == 0xa1); };
        }

        for (int i = 0; i < 2; ++i)
        {
            use(twin);
            CHECK(ownerOf(0xa1) == rock);
            CHECK(errorsWith(message) == before + 1); // told once
        }

        fs::remove(metaOf(twin));
        publishSaved(twin);
        CHECK(guidOnDisk(twin) != 0);
        CHECK(guidOnDisk(twin) != 0xa1);
        CHECK(guidInDatabase(twin) == guidOnDisk(twin));
        CHECK(guidInDatabase(rock) == 0xa1);
    }

    // The project is open under a junction or a mapped drive, but the MCP tools save under the real path. The file was
    // named as a copy of itself, with the advice to delete its only .vfmeta.
    TEST_CASE("one file under two paths is one asset")
    {
        Project project("VertexForge_VK1933_Junction");
        const fs::path real = project.root;
        project.addAsset("wood.vfImage", 0xb1, AssetType::Texture);
        const fs::path rock = project.addAsset("rock.vfMat", 0xa1, AssetType::Material);
        const Junction junction(real);
        project.root = junction.path();
        project.open();
        const fs::path known = project.root / "rock.vfMat";
        REQUIRE(ownerOf(0xa1) == known);
        const std::string text = "' has the same ID as '";
        const size_t before = errorsWith(text);

        writeText(rock, "{\"albedoTextureRef\": \"" + guidOf(0xb1).toString() + "\"}");
        for (int i = 0; i < 2; ++i)
        {
            publishSaved(fs::weakly_canonical(rock));
            CHECK(errorsWith(text) == before);
            CHECK(ownerOf(0xa1) == known);
            CHECK(AssetDatabase::instance().getDependencies(guidOf(0xa1)).size() == 1);
        }
        CHECK((AssetDatabase::instance().guidForNewMeta(fs::weakly_canonical(rock).string()) == guidOf(0xa1)));

        // A real copy is still named, although the path does not begin like the one of the project.
        publishSaved(fs::weakly_canonical(project.addAsset("twin.vfMat", 0xa1, AssetType::Material)));
        CHECK(errorsWith(text) == before + 1);
        CHECK(ownerOf(0xa1) == known);
        project.root = real; // to be removed
    }

    // A material may name a texture of another checkout of the project by its absolute path.
    TEST_CASE("the .vfmeta of a file outside the project is not to be deleted")
    {
        const Project project("VertexForge_VK1933_Checkout");
        const fs::path mine = project.addAsset("rock.vfImage", 0xa1, AssetType::Texture);
        project.open();
        const fs::path foreign =
            project.addAsset("../VertexForge_VK1933_OtherCheckout/rock.vfImage", 0xa1, AssetType::Texture)
                .lexically_normal();
        const size_t errors = errorsWith("the same ID as");
        const std::string warning = "is not in the project and has the same ID as '" + mine.generic_string();
        const size_t warnings = messagesWith(util::LogLevel::Warning, warning);

        CHECK(asset::AssetRef::fromPath(foreign.string()).getGUID().getValue() == 0xa1);
        events::EventDispatcher::instance().publish(events::scene::SceneSavedNotification{});
        CHECK(ownerOf(0xa1) == mine);
        CHECK(errorsWith("the same ID as") == errors);
        CHECK(messagesWith(util::LogLevel::Warning, warning) == warnings + 1);

        std::error_code ec;
        fs::remove_all(foreign.parent_path(), ec);
    }

    // The output is named after the source: ROCK.tga gives ROCK.vfImage. The file on disk stays rock.vfImage, and so
    // does the name that the lists and the .vfpak show.
    TEST_CASE("VK-1937: an asset keeps the spelling it has on disk when it is named in another case")
    {
        const Project project("VertexForge_VK1937_Spelling");
        const fs::path rock = project.addAsset("rock.vfImage", 0xa1, AssetType::Texture);
        const fs::path shouted = project.root / "ROCK.vfImage";
        project.open();

        SUBCASE("an import") { publishImported(shouted, AssetType::Texture); }
        SUBCASE("an import, and the .vfmeta is not there")
        {
            fs::remove(metaOf(rock));
            publishImported(shouted, AssetType::Texture);
        }
        SUBCASE("a reference") { CHECK(asset::AssetRef::fromPath(shouted.string()).getGUID().getValue() == 0xa1); }
        SUBCASE("a command") { CHECK(registerWithCommand(shouted, AssetType::Texture) == 0xa1); }
        SUBCASE("a save") { publishSaved(shouted); }

        const auto path = AssetDatabase::instance().getPath(guidOf(0xa1));
        REQUIRE(path.has_value());
        CHECK(*path == rock.generic_string());
        CHECK(guidInDatabase(rock) == 0xa1);
        CHECK(AssetDatabase::instance().getAssetCount() == 1);
    }

    // A folder copied in Explorer. The .vfmeta that was read last took the GUID, and nobody heard of it.
    TEST_CASE("opening a project names every asset that shares a GUID with another one")
    {
        const Project project("VertexForge_VK1933_SharedGuid");
        const std::string text = "' has the same ID as '";
        const size_t before = errorsWith(text);
        const fs::path rock = project.addAsset("m/rock.vfMesh", 0xa1);
        project.addAsset("m/wood.vfMat", 0xa2, AssetType::Material);

        SUBCASE("the asset that had it before keeps it, whatever the order of the files")
        {
            project.open();
            Project::close();
            // One is read before the original, one after it.
            const fs::path first = project.addAsset("a/rock.vfMesh", 0xa1);
            const fs::path last = project.addAsset("z/rock.vfMesh", 0xa1);
            const std::vector<fs::path> metaPaths{metaOf(first), metaOf(rock), metaOf(last)};
            std::vector<std::string> texts;
            for (const fs::path& path : metaPaths)
                texts.push_back(repo_scan::readFile(path));

            for (size_t session = 1; session <= 2; ++session)
            {
                CAPTURE(session);
                project.open();
                CHECK(ownerOf(0xa1) == rock);
                CHECK(errorsWith(text) == before + 2 * session); // one for each pair
                CHECK(errorsWith(first.generic_string() + text + rock.generic_string()) == session);
                CHECK(errorsWith(last.generic_string() + text + rock.generic_string()) == session);
                Project::close();
            }
            for (size_t i = 0; i < metaPaths.size(); ++i)
                CHECK(repo_scan::readFile(metaPaths[i]) == texts[i]);
        }
        SUBCASE("a rebuild in the session names them too")
        {
            project.open();
            project.addAsset("z/rock.vfMesh", 0xa1);
            CHECK(events::EventDispatcher::instance().execute(events::assetdb::RebuildDatabaseCommand{}));
            CHECK(errorsWith(text) == before + 1);
            CHECK(ownerOf(0xa1) == rock);
        }
        SUBCASE("without an index one of them has it, and the other one is named")
        {
            const fs::path last = project.addAsset("z/rock.vfMesh", 0xa1);
            project.open();
            CHECK(errorsWith(text) == before + 1);
            CHECK((ownerOf(0xa1) == rock || ownerOf(0xa1) == last));
        }
        SUBCASE("a .vfmeta whose asset is gone takes nothing over and is no pair")
        {
            for (const char* name : {"a/rock.vfMesh", "z/rock.vfMesh"})
                fs::remove(project.addAsset(name, 0xa1));
            project.open();
            CHECK(errorsWith(text) == before);
            CHECK(ownerOf(0xa1) == rock);
        }
    }

    TEST_CASE("VK-1933: Regenerate Metadata registers files that were copied in with their .vfmeta")
    {
        const Project project("VertexForge_VK1933_CopiedIn");
        const fs::path rock = project.addAsset("rock.vfMesh", 0xa1);
        project.open();

        SUBCASE("with a GUID of its own")
        {
            const fs::path wood = project.addAsset("wood.vfMat", 0xa2, AssetType::Material);
            const auto result = Project::regenerate();
            CHECK(result.assetsRegistered == 1);
            CHECK(result.failures.empty());
            CHECK(guidInDatabase(wood) == 0xa2);
        }
        SUBCASE("a copy of a known asset is named, and takes nothing over")
        {
            const fs::path twin = project.addAsset("twin.vfMesh", 0xa1);
            const auto result = Project::regenerate();
            CHECK(result.assetsRegistered == 0);
            REQUIRE(result.failures.size() == 1);
            CHECK(result.failures[0].find("have the same ID") != std::string::npos);
            CHECK(guidInDatabase(rock) == 0xa1);
            CHECK(guidInDatabase(twin) == 0);
        }
        SUBCASE("a copy that was there when the project opened gets a new GUID as the message says")
        {
            const fs::path twin = project.addAsset("twin.vfMesh", 0xa1);
            project.open();
            const auto result = Project::regenerate();
            REQUIRE(result.failures.size() == 1);
            CHECK(result.failures[0].find("Delete '" + metaOf(twin).string()) != std::string::npos);
            REQUIRE(fs::remove(metaOf(twin)));

            CHECK(Project::regenerate().failures.empty());
            CHECK(guidOnDisk(rock) == 0xa1);
            CHECK(guidOnDisk(twin) != 0);
            CHECK(guidOnDisk(twin) != 0xa1);
            CHECK(guidInDatabase(twin) == guidOnDisk(twin));
        }
        SUBCASE("an asset that was moved outside the editor")
        {
            fs::create_directories(project.root / "props");
            const fs::path moved = project.root / "props/rock.vfMesh";
            fs::rename(rock, moved);
            fs::rename(metaOf(rock), metaOf(moved));
            const auto result = Project::regenerate();
            CHECK(result.failures.empty());
            CHECK(guidInDatabase(moved) == 0xa1);
            CHECK(guidInDatabase(rock) == 0);
        }
    }
}
