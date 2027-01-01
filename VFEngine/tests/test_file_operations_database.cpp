#include "test_terrain_serializer_fixture.hpp"

#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <asset/AssetRef.hpp>
#include <events/EventDispatcher.hpp>
#include <events/project/FileOperationsEvents.hpp>
#include <events/project/ProjectEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <impl/asset/AssetDatabaseServiceImpl.hpp>
#include <impl/editor/UndoRedoServiceImpl.hpp>
#include <impl/project/FileOperationsServiceImpl.hpp>
#include <resource/AssetTypes.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "test_junction.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1930: the asset database did not hear of a copy, so nothing could refer to it until the next project open. It
// also took no notice of what lies in a folder that was moved or deleted.

namespace
{
    namespace fs = std::filesystem;
    using asset::AssetDatabase;
    using asset::AssetGUID;
    using asset::AssetMetadataSerializer;
    using resource::AssetType;

    // An open project with the real file operations, undo history and asset database service.
    struct Project
    {
        fs::path dir;
        services::AssetDatabaseServiceImpl database;
        std::shared_ptr<services::UndoRedoServiceImpl> history = std::make_shared<services::UndoRedoServiceImpl>();
        services::FileOperationsServiceImpl files;

        explicit Project(const char* name)
            : dir(fs::temp_directory_path() / name)
            , files(history, fs::temp_directory_path() / (std::string(name) + "_trash"))
        {
            removeFolders();
            fs::create_directories(dir);
            AssetDatabase::instance().clear();

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            dispatcher.registerQueryHandler<events::project::GetProjectPathQuery>(
                [this](const events::project::GetProjectPathQuery&) -> std::optional<std::string>
                {
                    return (dir / "game.vfproj").string();
                });
            database.registerEventHandlers();
        }
        ~Project()
        {
            events::EventDispatcher::instance().clear();
            AssetDatabase::instance().clear();
            removeFolders();
        }
        Project(const Project&) = delete;
        Project& operator=(const Project&) = delete;

        void open() const
        {
            events::project::ProjectLoadedNotification notification;
            notification.filePath = (dir / "game.vfproj").string();
            events::EventDispatcher::instance().publish(notification);
        }
        static void close()
        {
            events::EventDispatcher::instance().publish(events::project::ProjectClosedNotification{});
        }

        fs::path add(const std::string& name, uint64_t guid, AssetType type, const std::string& text) const
        {
            const fs::path path = dir / name;
            fs::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << text;
            asset::AssetMetadata metadata;
            metadata.guid = AssetGUID::fromValue(guid);
            metadata.type = type;
            REQUIRE(AssetMetadataSerializer::save(metadata, AssetMetadataSerializer::getMetaPath(path)));
            return path;
        }

        void removeFolders() const
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::remove_all(fs::path(dir) += "_trash", ec);
        }
    };

    uint64_t known(const fs::path& path)
    {
        return AssetDatabase::instance().getGUID(path.string()).value_or(AssetGUID::invalid()).getValue();
    }

    uint64_t onDisk(const fs::path& path)
    {
        const auto metadata = AssetMetadataSerializer::load(AssetMetadataSerializer::getMetaPath(path));
        return metadata ? metadata->guid.getValue() : 0;
    }

    // A material that refers to a texture by its GUID.
    std::string materialWith(uint64_t texture)
    {
        return "{\"albedoTextureRef\": \"" + AssetGUID::fromValue(texture).toString() + "\"}";
    }

    // The asset that references to this GUID lead to.
    fs::path ownerOf(uint64_t guid)
    {
        return AssetDatabase::instance().getPath(AssetGUID::fromValue(guid)).value_or("");
    }

    std::vector<uint64_t> dependentsOf(uint64_t guid)
    {
        std::vector<uint64_t> result;
        for (const AssetGUID& dependent : AssetDatabase::instance().getDependents(AssetGUID::fromValue(guid)))
            result.push_back(dependent.getValue());
        return result;
    }
}

TEST_SUITE("FileOperationsDatabase")
{
    TEST_CASE("VK-1930: a copy is in the asset database, also after a redo")
    {
        Project project("VertexForge_VK1930_Copy");
        const fs::path wood = project.add("wood.vfImage", 0xa1, AssetType::Texture, "image");
        const fs::path paint = project.add("paint.vfMat", 0xa2, AssetType::Material, materialWith(0xa1));
        project.open();
        const fs::path copy = project.dir / "paint_copy.vfMat";

        REQUIRE(project.files.copyFile(paint.string(), copy.string()).success);
        const uint64_t guid = known(copy);
        CHECK(guid != 0);
        CHECK(guid != 0xa2);
        CHECK(guid == onDisk(copy));
        CHECK(AssetDatabase::instance().getEntry(AssetGUID::fromValue(guid))->type == AssetType::Material);
        CHECK(known(paint) == 0xa2);
        CHECK(dependentsOf(0xa1).size() == 2); // the copy uses the texture as well

        REQUIRE(project.history->undo());
        CHECK(known(copy) == 0);
        CHECK(dependentsOf(0xa1) == std::vector<uint64_t>{0xa2});
        REQUIRE(project.history->redo());
        CHECK(known(copy) == guid);
        CHECK(onDisk(copy) == guid);
        CHECK(known(wood) == 0xa1);
    }

    TEST_CASE("VK-1930: every asset of a copied folder is in the asset database")
    {
        Project project("VertexForge_VK1930_CopyFolder");
        project.add("props/wood.vfImage", 0xa1, AssetType::Texture, "image");
        project.add("props/deep/paint.vfMat", 0xa2, AssetType::Material, materialWith(0xa1));
        project.open();

        REQUIRE(project.files.copyFile((project.dir / "props").string(), (project.dir / "more").string()).success);
        for (const char* name : {"more/wood.vfImage", "more/deep/paint.vfMat"})
        {
            CAPTURE(name);
            const fs::path copy = project.dir / name;
            CHECK(known(copy) != 0);
            CHECK(known(copy) == onDisk(copy));
        }
        CHECK(known(project.dir / "props/wood.vfImage") == 0xa1);
        CHECK(known(project.dir / "props/deep/paint.vfMat") == 0xa2);

        REQUIRE(project.history->undo());
        CHECK(known(project.dir / "more/wood.vfImage") == 0);
    }

    // renewFolderGuids() only warns when it cannot write a copy's .vfmeta.
    TEST_CASE("VK-1930: a copy that still has the GUID of its original takes nothing over")
    {
        Project project("VertexForge_VK1930_SameGuid");
        const fs::path wood = project.add("wood.vfImage", 0xa1, AssetType::Texture, "image");
        project.open();
        const fs::path copy = project.add("copy.vfImage", 0xa1, AssetType::Texture, "image");

        events::fileops::FileAddedNotification notification;
        notification.path = copy.string();
        events::EventDispatcher::instance().publish(notification);
        CHECK(known(wood) == 0xa1);
        CHECK(ownerOf(0xa1) == wood);
    }

    TEST_CASE("VK-1930: undoing a copy also removes the .vfmeta it got later")
    {
        Project project("VertexForge_VK1930_LateMeta");
        project.open();
        const fs::path rock = project.dir / "rock.vfMat"; // has no .vfmeta itself
        std::ofstream(rock, std::ios::binary) << "{}";
        const fs::path copy = project.dir / "rock_copy.vfMat";
        const fs::path copyMeta = AssetMetadataSerializer::getMetaPath(copy);

        REQUIRE(project.files.copyFile(rock.string(), copy.string()).success);
        REQUIRE_FALSE(fs::exists(copyMeta));
        const uint64_t guid = asset::AssetRef::fromPath(copy.string()).getGUID().getValue(); // something refers to it now
        REQUIRE(guid != 0);
        REQUIRE(fs::exists(copyMeta));

        REQUIRE(project.history->undo());
        CHECK_FALSE(fs::exists(copy));
        CHECK_FALSE(fs::exists(copyMeta));
        CHECK(known(copy) == 0);
        REQUIRE(project.history->redo());
        CHECK(fs::exists(copy));
        CHECK(onDisk(copy) == guid);
        CHECK(known(copy) == guid);
        CHECK(AssetDatabase::instance().getEntry(AssetGUID::fromValue(guid))->type == AssetType::Material);

        REQUIRE(project.history->undo());
        CHECK_FALSE(fs::exists(copyMeta));
        CHECK(project.files.copyFile(rock.string(), copy.string()).success);
        CHECK(fs::exists(rock));
    }

    // Two assets with one GUID come from files that were copied in Explorer.
    TEST_CASE("VK-1930: undoing a delete does not give the GUID of an original to its copy")
    {
        Project project("VertexForge_VK1930_DeleteTwin");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        const fs::path twin = project.add("props2/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        REQUIRE(ownerOf(0xa1) == rock);
        const auto deleteAndUndo = [&project](const fs::path& path)
        {
            REQUIRE(project.files.deleteFile(path.string()).success);
            REQUIRE(project.history->undo());
        };

        SUBCASE("a folder") { deleteAndUndo(twin.parent_path()); }
        SUBCASE("a file") { deleteAndUndo(twin); }
        CHECK(fs::exists(twin));
        CHECK(ownerOf(0xa1) == rock);

        deleteAndUndo(rock.parent_path());
        CHECK(ownerOf(0xa1) == rock);
    }

    TEST_CASE("VK-1930: undoing a delete takes the GUID back from a copy that got it meanwhile")
    {
        Project project("VertexForge_VK1930_TakenMeanwhile");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.add("floor.vfMat", 0xa2, AssetType::Material, "{\"baseMaterialRef\": \"" +
                                                                  AssetGUID::fromValue(0xa1).toString() + "\"}");
        project.open();
        const fs::path twin = project.add("twin.vfMat", 0xa1, AssetType::Material, "{}");
        SUBCASE("the copy was made in this session") { CHECK(asset::AssetRef::fromPath(twin.string()).isValid()); }
        SUBCASE("the copy was there when the project opened") { project.open(); }
        REQUIRE(ownerOf(0xa1) == rock);

        for (const fs::path& deleted : {rock, rock.parent_path()})
        {
            CAPTURE(deleted.string());
            REQUIRE(project.files.deleteFile(deleted.string()).success);
            const auto reference = asset::AssetRef::fromHexString(AssetGUID::fromValue(0xa1).toString());
            REQUIRE(fs::path(reference.resolve()) == twin);

            REQUIRE(project.history->undo());
            CHECK(ownerOf(0xa1) == rock);
            CHECK(dependentsOf(0xa1) == std::vector<uint64_t>{0xa2});
        }

        Project::close();
        project.open();
        CHECK(ownerOf(0xa1) == rock);
    }

    TEST_CASE("VK-1930: undoing a delete keeps what began to refer to the asset meanwhile")
    {
        Project project("VertexForge_VK1930_ReferredMeanwhile");
        const fs::path wood = project.add("props/wood.vfImage", 0xa1, AssetType::Texture, "image");
        project.open();
        project.add("wood_copy.vfImage", 0xa1, AssetType::Texture, "image");

        REQUIRE(project.files.deleteFile(wood.string()).success);
        const auto reference = asset::AssetRef::fromHexString(AssetGUID::fromValue(0xa1).toString());
        REQUIRE_FALSE(reference.resolve().empty()); // the copy has the GUID now
        const fs::path floor = project.add("floor.vfMat", 0xa2, AssetType::Material, materialWith(0xa1));
        events::resource::AssetSavedNotification saved;
        saved.filePath = floor.string();
        events::EventDispatcher::instance().publish(saved);
        REQUIRE(dependentsOf(0xa1) == std::vector<uint64_t>{0xa2});

        REQUIRE(project.history->undo());
        CHECK(ownerOf(0xa1) == wood);
        CHECK(dependentsOf(0xa1) == std::vector<uint64_t>{0xa2});
    }

    // The copy kept the GUID for good when a thread named it between the return of the file and its registration.
    TEST_CASE("VK-1930: undoing a delete gives the GUID back while other threads refer to a copy")
    {
        Project project("VertexForge_VK1930_Threads");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        const fs::path twin = project.add("props2/rock.vfMat", 0xa1, AssetType::Material, "{}");

        std::atomic<bool> stop = false;
        std::vector<std::jthread> threads;
        for (int i = 0; i < 4; ++i)
        {
            threads.emplace_back([&stop, path = twin.string()]
            {
                while (!stop)
                    (void)asset::AssetRef::fromPath(path).resolve();
            });
        }
        size_t lost = 0;
        for (int i = 0; i < 100; ++i)
        {
            const bool undone = project.files.deleteFile(rock.string()).success && project.history->undo();
            if (!undone || ownerOf(0xa1) != rock) ++lost;
        }
        stop = true;
        threads.clear();
        CHECK(lost == 0);
        CHECK(ownerOf(0xa1) == rock);
    }

    // The database is the only place that knows the GUID until the file is repaired.
    TEST_CASE("VK-1930: undoing a delete gives an asset with a damaged .vfmeta its GUID back")
    {
        Project project("VertexForge_VK1930_DamagedMeta");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        std::ofstream(AssetMetadataSerializer::getMetaPath(rock), std::ios::binary | std::ios::trunc) << "x";
        project.open();
        REQUIRE(known(rock) == 0xa1);

        fs::path deleted;
        SUBCASE("a file") { deleted = rock; }
        SUBCASE("a folder") { deleted = rock.parent_path(); }
        REQUIRE(project.files.deleteFile(deleted.string()).success);
        REQUIRE(known(rock) == 0);
        REQUIRE(project.history->undo());
        CHECK(known(rock) == 0xa1);
        CHECK(ownerOf(0xa1) == rock);
        CHECK(repo_scan::readFile(AssetMetadataSerializer::getMetaPath(rock)) == "x");
    }

    // The path of the copy led to a GUID that nobody had any more.
    TEST_CASE("VK-1930: a copy made outside the editor has the GUID once its original is deleted")
    {
        Project project("VertexForge_VK1930_OriginalDeleted");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        const fs::path twin = project.add("props2/rock.vfMat", 0xa1, AssetType::Material, "{}");
        SUBCASE("the copy was made in this session") { CHECK(asset::AssetRef::fromPath(twin.string()).isValid()); }
        SUBCASE("the copy was there when the project opened") { project.open(); }
        REQUIRE(ownerOf(0xa1) == rock);

        REQUIRE(project.files.deleteFile(rock.parent_path().string()).success);
        const auto reference = asset::AssetRef::fromPath(twin.string());
        CHECK(reference.getGUID().getValue() == 0xa1);
        CHECK(fs::path(reference.resolve()) == twin);
    }

    TEST_CASE("VK-1930: another asset can take the place of a copy that was made outside the editor")
    {
        Project project("VertexForge_VK1930_PlaceOfCopy");
        const fs::path rock = project.add("props/rock.vfMat", 0xa1, AssetType::Material, "{}");
        project.open();
        const fs::path twin = project.add("props2/rock.vfMat", 0xa1, AssetType::Material, "{}");
        REQUIRE(asset::AssetRef::fromPath(twin.string()).getGUID().getValue() == 0xa1);
        const fs::path moved = project.dir / "props3";

        SUBCASE("deleted") { REQUIRE(project.files.deleteFile(twin.string()).success); }
        SUBCASE("moved") { REQUIRE(project.files.moveFile(twin.parent_path().string(), moved.string()).success); }
        project.add("props2/rock.vfMat", 0xd1, AssetType::Material, "{}"); // from version control
        const auto reference = asset::AssetRef::fromPath(twin.string());
        CHECK(reference.getGUID().getValue() == 0xd1);
        CHECK(fs::path(reference.resolve()) == twin);
        CHECK(ownerOf(0xa1) == rock);
    }

    TEST_CASE("VK-1930: a moved folder takes the paths of its assets along")
    {
        Project project("VertexForge_VK1930_MoveFolder");
        const fs::path wood = project.add("props/deep/wood.vfImage", 0xa1, AssetType::Texture, "image");
        const fs::path rock = project.add("props2/rock.vfMesh", 0xa2, AssetType::Mesh, "mesh");
        project.open();
        const fs::path moved = project.dir / "things/deep/wood.vfImage";

        REQUIRE(project.files.moveFile((project.dir / "props").string(), (project.dir / "things").string()).success);
        CHECK(known(moved) == 0xa1);
        CHECK(known(wood) == 0);
        CHECK(known(rock) == 0xa2);

        REQUIRE(project.history->undo());
        CHECK(known(wood) == 0xa1);
        CHECK(known(moved) == 0);
        REQUIRE(project.history->redo());
        CHECK(known(moved) == 0xa1);
    }

    TEST_CASE("VK-1930: a deleted folder leaves the asset database, and comes back with an undo")
    {
        Project project("VertexForge_VK1930_DeleteFolder");
        const fs::path wood = project.add("props/wood.vfImage", 0xa1, AssetType::Texture, "image");
        const fs::path inside = project.add("props/inside.vfMat", 0xa2, AssetType::Material, materialWith(0xa1));
        const fs::path outside = project.add("outside.vfMat", 0xa3, AssetType::Material, materialWith(0xa1));
        project.open();
        REQUIRE(dependentsOf(0xa1).size() == 2);

        REQUIRE(project.files.deleteFile((project.dir / "props").string()).success);
        CHECK(known(wood) == 0);
        CHECK(known(inside) == 0);
        CHECK(known(outside) == 0xa3);

        REQUIRE(project.history->undo());
        CHECK(known(wood) == 0xa1);
        CHECK(known(inside) == 0xa2);
        CHECK(dependentsOf(0xa1).size() == 2);
    }

    // The undo wrote back the text that each referring file had before the move, and every edit made since was lost.
    TEST_CASE("undoing a move takes back the references and nothing else")
    {
        Project project("VertexForge_VK1930_UndoReferences");
        const fs::path wood = project.add("wood.vfImage", 0xa1, AssetType::Texture, "image");
        const fs::path oak = project.dir / "oak.vfImage";
        const auto materialText = [](const fs::path& texture, double roughness)
        {
            return nlohmann::json{{"albedoTextureRefPath", texture.string()}, {"roughness", roughness}}.dump(2);
        };
        const auto contentOf = [](const fs::path& path)
        {
            return nlohmann::json::parse(repo_scan::readFile(path));
        };
        const fs::path floor = project.add("floor.vfMat", 0xa2, AssetType::Material, materialText(wood, 0.5));
        project.open();

        REQUIRE(project.files.moveFile(wood.string(), oak.string()).success);
        REQUIRE(contentOf(floor) == nlohmann::json::parse(materialText(oak, 0.5)));

        // Both saved after the move.
        project.add("floor.vfMat", 0xa2, AssetType::Material, materialText(oak, 0.9));
        const fs::path wall = project.add("wall.vfMat", 0xa3, AssetType::Material, materialText(oak, 0.1));
        events::resource::AssetSavedNotification saved;
        saved.filePath = wall.string();
        events::EventDispatcher::instance().publish(saved);

        REQUIRE(project.history->undo());
        CHECK(contentOf(floor) == nlohmann::json::parse(materialText(wood, 0.9)));
        CHECK(contentOf(wall) == nlohmann::json::parse(materialText(wood, 0.1)));
        CHECK(dependentsOf(0xa1).size() == 2);

        REQUIRE(project.history->redo());
        CHECK(contentOf(floor) == nlohmann::json::parse(materialText(oak, 0.9)));
        CHECK(contentOf(wall) == nlohmann::json::parse(materialText(oak, 0.1)));
        CHECK(dependentsOf(0xa1).size() == 2);
    }

    TEST_CASE("a rename that changes only the case reaches the database and the references")
    {
        Project project("VertexForge_VK1930_CaseDatabase");
        const fs::path wood = project.add("props/Wood.vfImage", 0xa1, AssetType::Texture, "image");
        const fs::path renamed = project.dir / "props/wood.vfImage";
        const auto materialText = [](fs::path texture)
        {
            return nlohmann::json{{"albedoTextureRefPath", texture.make_preferred().string()}}.dump(2);
        };
        const fs::path paint = project.add("paint.vfMat", 0xa2, AssetType::Material, materialText(wood));
        project.open();

        REQUIRE(project.files.moveFile(wood.string(), renamed.string()).success);
        CHECK(known(renamed) == 0xa1);
        CHECK(known(wood) == 0);
        CHECK(nlohmann::json::parse(repo_scan::readFile(paint)) == nlohmann::json::parse(materialText(renamed)));

        REQUIRE(project.files.moveFile((project.dir / "props").string(), (project.dir / "Props").string()).success);
        CHECK(known(project.dir / "Props/wood.vfImage") == 0xa1);
        CHECK(known(renamed) == 0);

        REQUIRE(project.history->undo());
        REQUIRE(project.history->undo());
        CHECK(known(wood) == 0xa1);
        CHECK(known(renamed) == 0);
        CHECK(nlohmann::json::parse(repo_scan::readFile(paint)) == nlohmann::json::parse(materialText(wood)));
        CHECK(dependentsOf(0xa1) == std::vector<uint64_t>{0xa2});
    }

    // A worker thread that refers to a copy may ask who has the GUID just before the main thread deletes that asset.
    TEST_CASE("no path leads to a GUID that nobody has")
    {
        const Project project("VertexForge_VK1930_NobodysGuid");
        auto& db = AssetDatabase::instance();
        const std::string twin = "C:/game/twin.vfMat";
        const AssetGUID rock = db.registerAsset("C:/game/rock.vfMat", AssetType::Material);
        CHECK(db.addPath(rock, twin));
        CHECK_FALSE(db.addPath(rock, twin)); // known already
        CHECK(known(twin) == rock.getValue());

        db.unregisterAsset(rock);
        CHECK(known(twin) == 0);
        CHECK_FALSE(db.addPath(rock, twin));
        CHECK(known(twin) == 0);
    }

    TEST_CASE("an asset gets a GUID only while its owner is the one that the caller saw")
    {
        const Project project("VertexForge_VK1930_OwnerSeen");
        auto& db = AssetDatabase::instance();
        const std::string rock = "C:/game/rock.vfMat";
        const std::string twin = "C:/game/twin.vfMat";
        const AssetGUID guid = AssetGUID::fromValue(0xa1);
        const auto registerTwin = [&](const std::optional<std::string>& owner)
        {
            return db.registerAssetIfOwnedBy(owner, guid, twin, AssetType::Material, "", "");
        };

        CHECK_FALSE(registerTwin(rock)); // rock is gone again
        CHECK(ownerOf(0xa1).empty());
        CHECK(known(twin) == 0);
        db.registerAssetWithGUID(guid, rock, AssetType::Material);
        CHECK_FALSE(registerTwin(std::nullopt)); // rock came back
        CHECK(ownerOf(0xa1) == rock);
        CHECK(known(twin) == 0);

        CHECK(registerTwin(rock));
        CHECK(ownerOf(0xa1) == twin);
        db.unregisterAsset(guid);
        CHECK(registerTwin(std::nullopt));
        CHECK(known(twin) == 0xa1);
    }

    TEST_CASE("getAssetsAt finds one asset or a whole folder, in any case")
    {
        Project project("VertexForge_VK1930_AssetsAt");
        auto& db = AssetDatabase::instance();
        const AssetGUID a = db.registerAsset("C:/game/props/a.vfMesh", AssetType::Mesh);
        db.registerAsset("C:/game/props/deep/b.vfMesh", AssetType::Mesh);
        db.registerAsset("C:/game/props2/c.vfMesh", AssetType::Mesh);

        CHECK(db.getAssetsAt("C:/game/props").size() == 2);
        CHECK(db.getAssetsAt("c:\\GAME\\Props\\").size() == 2);
        CHECK(db.getAssetsAt("C:/game").size() == 3);
        CHECK(db.getAssetsAt("C:/game/prop").empty());
        CHECK(db.getAssetsAt("").empty());
        const auto one = db.getAssetsAt("C:/game/props/a.vfMesh");
        REQUIRE(one.size() == 1);
        CHECK((one[0].guid == a));
    }

    // The undo wrote the bytes of a terrain back in text mode, which changes every 0x0A in the file and stops at the
    // first 0x1A.
    TEST_CASE("undoing the move of a terrain's material leaves the terrain readable")
    {
        Project project("VertexForge_VK1930_TerrainMaterial");
        const fs::path material = project.add("ground.vfTerrainMat", 0xa1, AssetType::Material, "{}");
        const fs::path moved = project.dir / "a_much_longer_name_than_before.vfTerrainMat";
        const fs::path terrainPath = project.dir / "island.vfTerrain";

        const terrain::TerrainTileConfig config = makeTerrainTestConfig(terrain::TileResolution::Low);
        const std::vector<terrain::TileCoord> coords{{0, 0}, {1, 0}};
        const auto grid = makePopulatedTerrainTestGrid(config, coords, true);
        REQUIRE(terrain::TerrainSerializer::save(
            makeTerrainTestSaveParams(terrainPath.string(), *grid, config, material.string())));
        const auto before = readTerrainTestFileBytes(terrainPath);
        project.open();

        REQUIRE(project.files.moveFile(material.string(), moved.string()).success);
        TerrainFileSnapshot snapshot;
        REQUIRE(readTerrainTestSnapshot(terrainPath.string(), snapshot));
        CHECK(snapshot.header.materialPath == moved.string());

        REQUIRE(project.history->undo());
        CHECK((readTerrainTestFileBytes(terrainPath) == before));
    }
}
