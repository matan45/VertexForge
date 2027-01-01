#include <doctest.h>

#include <asset/AssetGUID.hpp>
#include <asset/AssetMetadata.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <events/EventDispatcher.hpp>
#include <events/project/ProjectEvents.hpp>
#include <impl/editor/UndoRedoServiceImpl.hpp>
#include <impl/project/AssetSidecars.hpp>
#include <impl/project/FileOperationsServiceImpl.hpp>
#include <print/Log.hpp>
#include <resource/AssetTypes.hpp>
#include <terrain/TerrainHeightLayerStore.hpp>
#include <terrain/TerrainLayerSidecar.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1902: the .vfCollider sidecar of a mesh (its generated convex hulls) stayed behind when the content browser moved,
// renamed, copied or deleted the mesh, so the mesh lost its hulls and the next mesh of that name found them. Undoing a
// copy left every sidecar of the copy behind, and redoing it brought back the file alone.

namespace
{
    namespace fs = std::filesystem;

    void put(const fs::path& path, std::string_view text)
    {
        std::ofstream(path, std::ios::binary) << text;
    }

    std::string read(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    // A temp folder with the file operations over a real undo history and a trash folder of its own, never the
    // editor's. No project is open, so no references are scanned.
    struct Project
    {
        fs::path dir;
        std::shared_ptr<services::UndoRedoServiceImpl> history = std::make_shared<services::UndoRedoServiceImpl>();
        services::FileOperationsServiceImpl files{history, dir / "trash"};

        explicit Project(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir / "moved");
            events::EventDispatcher::instance().registerQueryHandler<events::project::GetProjectPathQuery>(
                [](const events::project::GetProjectPathQuery&) -> std::optional<std::string> { return std::nullopt; });
        }
        ~Project()
        {
            events::EventDispatcher::instance().unregisterQueryHandler<events::project::GetProjectPathQuery>();
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        Project(const Project&) = delete;
        Project& operator=(const Project&) = delete;

        static asset::AssetGUID putMeta(const fs::path& file, resource::AssetType type)
        {
            asset::AssetMetadata meta;
            meta.guid = asset::AssetGUID::generate();
            meta.type = type;
            REQUIRE(asset::AssetMetadataSerializer::save(meta, metaOf(file)));
            return meta.guid;
        }

        static void putLayers(const fs::path& file, const asset::AssetGUID& guid, uint64_t generation = 7)
        {
            terrain::TerrainLayerSidecarMeta meta;
            meta.terrainGuid = guid.getValue();
            meta.generationId = generation;
            REQUIRE(terrain::writeTerrainLayerSidecar(layers(file), meta, terrain::TerrainHeightLayerStore{}));
        }

        // A mesh with its metadata and its hulls.
        fs::path addMesh(const char* name) const
        {
            const fs::path mesh = dir / name;
            fs::create_directories(mesh.parent_path());
            put(mesh, "mesh");
            put(collider(mesh), "hulls");
            putMeta(mesh, resource::AssetType::Mesh);
            return mesh;
        }

        // A terrain with its metadata and its edit layers, which name it by GUID.
        fs::path addTerrain(const char* name) const
        {
            const fs::path file = dir / name;
            fs::create_directories(file.parent_path());
            put(file, "terrain");
            putLayers(file, putMeta(file, resource::AssetType::Terrain));
            return file;
        }

        // What AsyncFileOperations does with a selection (its own source is pinned below).
        bool paste(std::vector<std::string> selection, bool isMove)
        {
            services::dropSidecarsOfSelectedAssets(selection);
            const std::string target = (dir / "moved").string();
            if (isMove)
                return files.moveFiles(selection, target).success;

            bool success = true;
            history->beginBatch("Paste");
            for (const std::string& path : selection)
                success &= files.copyFile(path, target).success;
            history->endBatch();
            return success;
        }

        std::vector<fs::path> trash() const
        {
            std::error_code ec;
            std::vector<fs::path> result;
            for (const auto& entry : fs::directory_iterator(dir / "trash", ec))
                result.push_back(entry.path());
            return result;
        }

        static fs::path collider(const fs::path& mesh) { return fs::path(mesh) += ".vfCollider"; }
        static fs::path layers(const fs::path& file) { return terrain::terrainLayerSidecarPath(file); }
        static fs::path metaOf(const fs::path& mesh) { return asset::AssetMetadataSerializer::getMetaPath(mesh); }

        static asset::AssetGUID guidOf(const fs::path& mesh)
        {
            const auto meta = asset::AssetMetadataSerializer::load(metaOf(mesh));
            REQUIRE(meta.has_value());
            return meta->guid;
        }

        static terrain::TerrainLayerSidecarMeta layersMeta(const fs::path& file)
        {
            terrain::TerrainLayerSidecarMeta meta;
            REQUIRE((terrain::peekTerrainLayerSidecar(layers(file), meta) == terrain::TerrainLayerSidecarStatus::Ok));
            return meta;
        }
        static uint64_t layersGuid(const fs::path& file) { return layersMeta(file).terrainGuid; }

        static bool complete(const fs::path& mesh)
        {
            return read(mesh) == "mesh" && read(collider(mesh)) == "hulls" && fs::exists(metaOf(mesh));
        }

        // As the names are written on disk: Windows finds a file in any case.
        static std::set<std::string> namesIn(const fs::path& folder)
        {
            std::set<std::string> names;
            for (const auto& entry : fs::directory_iterator(folder))
                names.insert(entry.path().filename().string());
            return names;
        }

        static bool gone(const fs::path& mesh)
        {
            return !fs::exists(mesh) && !fs::exists(collider(mesh)) && !fs::exists(metaOf(mesh));
        }
    };

    // Counts the "could not move the sidecar" warnings about one file. Release logs only errors, so it turns them on.
    struct SidecarWarnings
    {
        bool previous = std::exchange(util::engineLogsEnabled, true);
        size_t start = static_cast<size_t>(util::logSequenceCounter.load());

        ~SidecarWarnings() { util::engineLogsEnabled = previous; }

        size_t about(std::string_view fileName) const
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            return static_cast<size_t>(std::ranges::count_if(util::imguiConsoleBuffer, [&](const auto& line)
            {
                return line.sequenceNumber >= start
                    && line.message.find("Could not move the sidecar") != std::string::npos
                    && line.message.find(fileName) != std::string::npos;
            }));
        }
    };
}

TEST_SUITE("FileOperationsSidecars")
{
    TEST_CASE("VK-1902: a moved mesh keeps its hulls, through undo and redo")
    {
        Project project("VertexForge_VK1902_Move");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path moved = project.dir / "moved" / "box.vfMesh"; // moved and renamed

        REQUIRE(project.files.moveFile(mesh.string(), moved.string()).success);
        CHECK(Project::gone(mesh));
        CHECK(Project::complete(moved));

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK(Project::gone(moved));

        REQUIRE(project.history->redo());
        CHECK(Project::gone(mesh));
        CHECK(Project::complete(moved));
    }

    TEST_CASE("VK-1902: a copied mesh gets its own metadata and hulls, and undo removes them")
    {
        Project project("VertexForge_VK1902_Copy");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path copy = project.dir / "copy.vfMesh";
        put(Project::collider(copy), "hulls of a mesh that is gone");

        REQUIRE(project.files.copyFile(mesh.string(), copy.string()).success);
        CHECK(Project::complete(mesh));
        CHECK(Project::complete(copy));
        const asset::AssetGUID copyGuid = Project::guidOf(copy);
        CHECK(copyGuid.isValid());
        CHECK((copyGuid != Project::guidOf(mesh)));

        REQUIRE(project.history->undo());
        CHECK(Project::gone(copy));
        CHECK(Project::complete(mesh));

        REQUIRE(project.history->redo());
        CHECK(Project::complete(copy));
        CHECK((Project::guidOf(copy) == copyGuid)); // what a later command wrote about the copy still names it

        REQUIRE(project.history->undo());
        CHECK(Project::gone(copy));
    }

    TEST_CASE("undoing the copy of a terrain removes its edit layers too")
    {
        Project project("VertexForge_VK1902_CopyTerrain");
        const fs::path terrain = project.dir / "island.vfTerrain";
        const fs::path copy = project.dir / "copy.vfTerrain";
        put(terrain, "terrain");
        put(fs::path(terrain) += ".vfterrainlayers", "layers");

        REQUIRE(project.files.copyFile(terrain.string(), copy.string()).success);
        CHECK(fs::exists(fs::path(copy) += ".vfterrainlayers"));

        REQUIRE(project.history->undo());
        CHECK_FALSE(fs::exists(copy));
        CHECK_FALSE(fs::exists(fs::path(copy) += ".vfterrainlayers"));
        CHECK(fs::exists(fs::path(terrain) += ".vfterrainlayers"));

        REQUIRE(project.history->redo());
        CHECK(fs::exists(copy));
        CHECK(read(fs::path(copy) += ".vfterrainlayers") == "layers");
    }

    TEST_CASE("VK-1902: a deleted mesh takes its hulls to the trash and back")
    {
        Project project("VertexForge_VK1902_Delete");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const asset::AssetGUID guid = Project::guidOf(mesh);

        REQUIRE(project.files.deleteFile(mesh.string()).success);
        CHECK(Project::gone(mesh));
        CHECK(project.trash().size() == 3);

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK((Project::guidOf(mesh) == guid));
        CHECK(project.trash().empty());

        REQUIRE(project.history->redo());
        CHECK(Project::gone(mesh));
    }

    TEST_CASE("VK-1902: hulls already at a move target give way to the ones the mesh brings")
    {
        Project project("VertexForge_VK1902_MoveOver");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path moved = project.dir / "moved" / "crate.vfMesh";
        put(Project::collider(moved), "hulls of a mesh that is gone");

        REQUIRE(project.files.moveFile(mesh.string(), moved.string()).success);
        CHECK(Project::gone(mesh));
        CHECK(Project::complete(moved));

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK(Project::gone(moved));
    }

    // VK-1930: references resolve through the GUID in a .vfmeta, and .vfterrainlayers may be the only copy of a terrain's
    // layers. A move used to replace them without a word, and a copy without metadata adopted them.
    TEST_CASE("VK-1930: an asset does not land on what is left of another one")
    {
        Project project("VertexForge_VK1930_Leftover");
        const fs::path source = project.addTerrain("island.vfTerrain");
        const asset::AssetGUID guid = Project::guidOf(source);
        const fs::path dest = project.dir / "moved" / "island.vfTerrain";
        fs::path leftover;
        SUBCASE("metadata")
        {
            leftover = Project::metaOf(dest);
            Project::putMeta(dest, resource::AssetType::Terrain);
        }
        SUBCASE("metadata that cannot be read")
        {
            leftover = Project::metaOf(dest);
            put(leftover, "not json");
        }
        SUBCASE("edit layers of another terrain")
        {
            leftover = Project::layers(dest);
            Project::putLayers(dest, asset::AssetGUID::generate());
        }
        SUBCASE("edit layers that cannot be read")
        {
            leftover = Project::layers(dest);
            put(leftover, "layers");
        }
        const std::string before = read(leftover);

        for (const bool isMove : {true, false})
        {
            CAPTURE(isMove);
            const auto result = isMove ? project.files.moveFile(source.string(), dest.string())
                                       : project.files.copyFile(source.string(), dest.string());
            CHECK_FALSE(result.success);
            CHECK(result.errorMessage.find(leftover.string()) != std::string::npos);
            REQUIRE(result.conflicts.size() == 1);
            CHECK(result.conflicts[0] == leftover.string());
            CHECK(read(leftover) == before);
            CHECK_FALSE(fs::exists(dest));
            CHECK((Project::guidOf(source) == guid));
            CHECK(Project::layersGuid(source) == guid.getValue());
            CHECK_FALSE(project.history->canUndo());
        }
    }

    TEST_CASE("VK-1930: a copy without metadata does not adopt the metadata of a lost asset")
    {
        Project project("VertexForge_VK1930_Adopt");
        const fs::path source = project.dir / "plain.vfMesh";
        const fs::path copy = project.dir / "moved" / "plain.vfMesh";
        put(source, "mesh");
        const asset::AssetGUID lost = Project::putMeta(copy, resource::AssetType::Mesh);

        CHECK_FALSE(project.files.copyFile(source.string(), copy.string()).success);
        CHECK_FALSE(fs::exists(copy));
        CHECK((Project::guidOf(copy) == lost));
    }

    TEST_CASE("VK-1930: edit layers moved before their terrain do not stop it")
    {
        Project project("VertexForge_VK1930_LayersFirst");
        const fs::path island = project.addTerrain("island.vfTerrain");
        const fs::path moved = project.dir / "moved" / "island.vfTerrain";
        const uint64_t guid = Project::guidOf(island).getValue();

        REQUIRE(project.files.moveFile(Project::layers(island).string(), Project::layers(moved).string()).success);
        REQUIRE(project.files.moveFile(island.string(), moved.string()).success);
        CHECK(Project::layersGuid(moved) == guid);

        REQUIRE(project.history->undo());
        REQUIRE(project.history->undo());
        CHECK(Project::layersGuid(island) == guid);
        REQUIRE(project.history->redo());
        REQUIRE(project.history->redo());
        CHECK(Project::layersGuid(moved) == guid);
        CHECK(read(moved) == "terrain");
    }

    // Both files name the same terrain: one is a backup, or came back from version control.
    TEST_CASE("VK-1930: a terrain with edit layers does not replace another version of them")
    {
        Project project("VertexForge_VK1930_LayersBackup");
        const fs::path island = project.addTerrain("island.vfTerrain");
        const fs::path moved = project.dir / "moved" / "island.vfTerrain";
        const asset::AssetGUID guid = Project::guidOf(island);
        const auto undo = [&project] { return project.history->undo(); };
        std::function<bool()> step = [&] { return project.files.moveFile(island.string(), moved.string()).success; };
        fs::path target = moved;
        SUBCASE("move") {}
        SUBCASE("redo of a move")
        {
            REQUIRE(step());
            REQUIRE(undo());
            step = [&project] { return project.history->redo(); };
        }
        SUBCASE("undo of a move")
        {
            REQUIRE(step());
            step = undo;
            target = island;
        }
        SUBCASE("undo of a delete")
        {
            REQUIRE(project.files.deleteFile(island.string()).success);
            step = undo;
            target = island;
        }

        Project::putLayers(target, guid, 5);
        CHECK_FALSE(step());
        CHECK_FALSE(fs::exists(target));
        CHECK(Project::layersMeta(target).generationId == 5);

        fs::remove(Project::layers(target));
        CHECK(step()); // nothing was lost by the refusal
        CHECK(read(target) == "terrain");
        CHECK(Project::layersMeta(target).generationId == 7);
        CHECK((Project::guidOf(target) == guid));
    }

    TEST_CASE("VK-1930: a deleted terrain whose own edit layers could not go comes back to them")
    {
        Project project("VertexForge_VK1930_LockedLayers");
        const fs::path island = project.addTerrain("island.vfTerrain");
        SUBCASE("on delete")
        {
            const std::ifstream reader(Project::layers(island), std::ios::binary); // blocks the rename
            REQUIRE(reader.is_open());
            REQUIRE(project.files.deleteFile(island.string()).success);
        }
        SUBCASE("on redo")
        {
            REQUIRE(project.files.deleteFile(island.string()).success);
            REQUIRE(project.history->undo());
            const std::ifstream reader(Project::layers(island), std::ios::binary);
            REQUIRE(reader.is_open());
            REQUIRE(project.history->redo());
        }
        REQUIRE_FALSE(fs::exists(island));
        REQUIRE(fs::exists(Project::layers(island)));

        REQUIRE(project.history->undo());
        CHECK(read(island) == "terrain");
        CHECK(Project::layersMeta(island).generationId == 7);
    }

    TEST_CASE("VK-1930: undo and redo do not replace what was made at the path since")
    {
        Project project("VertexForge_VK1930_Undo");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path other = project.dir / "moved" / "crate.vfMesh";
        const auto undo = [&project] { return project.history->undo(); };
        const auto redo = [&project] { return project.history->redo(); };
        std::function<bool()> step;
        fs::path target;
        SUBCASE("undo of a move")
        {
            REQUIRE(project.files.moveFile(mesh.string(), other.string()).success);
            step = undo;
            target = mesh;
        }
        SUBCASE("redo of a move")
        {
            REQUIRE(project.files.moveFile(mesh.string(), other.string()).success);
            REQUIRE(undo());
            step = redo;
            target = other;
        }
        SUBCASE("redo of a copy")
        {
            REQUIRE(project.files.copyFile(mesh.string(), other.string()).success);
            REQUIRE(undo());
            step = redo;
            target = other;
        }
        SUBCASE("undo of a delete")
        {
            REQUIRE(project.files.deleteFile(mesh.string()).success);
            step = undo;
            target = mesh;
        }

        put(target, "a new mesh");
        CHECK_FALSE(step());
        CHECK(read(target) == "a new mesh");
        fs::remove(target);

        const asset::AssetGUID lost = Project::putMeta(target, resource::AssetType::Mesh);
        CHECK_FALSE(step());
        CHECK_FALSE(fs::exists(target));
        CHECK((Project::guidOf(target) == lost));
        fs::remove(Project::metaOf(target));

        CHECK(step()); // nothing was lost by the refusals
        CHECK(Project::complete(target));
    }

    TEST_CASE("a rename may change only the case of a name")
    {
        Project project("VertexForge_VK1930_CaseRename");
        const fs::path folder = project.dir / "props";
        const fs::path mesh = project.addMesh("props/Crate.vfMesh");
        const fs::path island = project.addTerrain("props/Island.vfTerrain");
        const asset::AssetGUID meshGuid = Project::guidOf(mesh);
        const std::set<std::string> before = Project::namesIn(folder);
        REQUIRE(before.size() == 6);

        SUBCASE("a file, with its sidecars")
        {
            const std::set<std::string> after{"crate.vfMesh", "crate.vfMesh.vfmeta", "crate.vfMesh.vfCollider",
                                              "island.vfTerrain", "island.vfTerrain.vfmeta",
                                              Project::layers("island.vfTerrain").string()};
            REQUIRE(project.files.moveFile(mesh.string(), (folder / "crate.vfMesh").string()).success);
            REQUIRE(project.files.moveFile(island.string(), (folder / "island.vfTerrain").string()).success);
            CHECK((Project::namesIn(folder) == after));

            REQUIRE(project.history->undo());
            REQUIRE(project.history->undo());
            CHECK((Project::namesIn(folder) == before));
            REQUIRE(project.history->redo());
            REQUIRE(project.history->redo());
            CHECK((Project::namesIn(folder) == after));
        }
        SUBCASE("a folder")
        {
            REQUIRE(project.files.moveFile(folder.string(), (project.dir / "Props").string()).success);
            CHECK(Project::namesIn(project.dir).contains("Props"));
            REQUIRE(project.history->undo());
            CHECK(Project::namesIn(project.dir).contains("props"));
            REQUIRE(project.history->redo());
            CHECK(Project::namesIn(project.dir).contains("Props"));
            CHECK((Project::namesIn(folder) == before));
        }
        SUBCASE("but another file of that name still stops it")
        {
            const fs::path other = project.addMesh("props/box.vfMesh");
            CHECK_FALSE(project.files.moveFile(mesh.string(), (folder / "BOX.vfMesh").string()).success);
            CHECK_FALSE(project.files.moveFile(mesh.string(), mesh.string()).success);
            CHECK_FALSE(project.files.copyFile(mesh.string(), (folder / "crate.vfMesh").string()).success);
            CHECK(Project::complete(other));
            CHECK_FALSE(project.history->canUndo());
        }
        CHECK(Project::complete(mesh));
        CHECK((Project::guidOf(mesh) == meshGuid));
        CHECK(Project::layersGuid(island) == Project::guidOf(island).getValue());
    }

    // Tests does not compile the editor: pinned as source.
    TEST_CASE("the rename popup lets a change of case through")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const std::string code = repo_scan::stripComments(repo_scan::readFile(
            *root / "VFEngine" / "editor" / "windows" / "contentbrowser" / "ContentBrowserModals.cpp"));
        CHECK(code.find("!fs::exists(newPath) || launch::renamesCaseOnly(selectedFile, newPath)") !=
              std::string::npos);
    }

    TEST_CASE("VK-1930: a deleted asset whose own metadata could not go comes back to it")
    {
        Project project("VertexForge_VK1930_OwnMeta");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const asset::AssetGUID guid = Project::guidOf(mesh);
        {
            const std::ifstream reader(Project::metaOf(mesh), std::ios::binary); // blocks the rename
            REQUIRE(reader.is_open());
            REQUIRE(project.files.deleteFile(mesh.string()).success);
        }
        CHECK(fs::exists(Project::metaOf(mesh)));

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK((Project::guidOf(mesh) == guid));

        REQUIRE(project.history->redo());
        CHECK(Project::gone(mesh)); // this time it could
        REQUIRE(project.history->undo());
        CHECK((Project::guidOf(mesh) == guid));
    }

    // The content browser lists .vfCollider and .vfterrainlayers files, so "select all" holds an asset and its sidecar.
    // The order is arbitrary: the selection is an unordered_set.
    TEST_CASE("VK-1902: a sidecar selected with its asset is left to the asset")
    {
        const fs::path folder = fs::path("C:/project") / "assets";
        const std::string mesh = (folder / "crate.vfMesh").string();
        const std::string hulls = mesh + ".vfCollider";
        const std::string island = (folder / "island.vfTerrain").string();
        const std::string layers = island + ".vfterrainlayers";
        const std::string alone = (folder / "other.vfMesh.vfCollider").string();

        std::vector<std::string> selection{hulls, mesh, alone, island, layers};
        services::dropSidecarsOfSelectedAssets(selection);
        CHECK((selection == std::vector<std::string>{mesh, alone, island}));

        // The same file, spelled with the other separator.
        selection = {fs::path(hulls).generic_string(), fs::path(mesh).make_preferred().string()};
        services::dropSidecarsOfSelectedAssets(selection);
        CHECK(selection.size() == 1);
    }

    TEST_CASE("VK-1902: a mesh and its hulls pasted together arrive once, in either order")
    {
        Project project("VertexForge_VK1902_Both");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path moved = project.dir / "moved" / "crate.vfMesh";
        std::vector<std::string> selection{mesh.string(), Project::collider(mesh).string()};
        bool isMove = false;
        SUBCASE("copied, the mesh first") {}
        SUBCASE("copied, the hulls first") { std::swap(selection[0], selection[1]); }
        SUBCASE("moved, the mesh first") { isMove = true; }
        SUBCASE("moved, the hulls first")
        {
            isMove = true;
            std::swap(selection[0], selection[1]);
        }

        CHECK(project.paste(selection, isMove));
        CHECK(Project::complete(moved));
        CHECK((isMove ? Project::gone(mesh) : Project::complete(mesh)));

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK(Project::gone(moved));

        REQUIRE(project.history->redo());
        CHECK(Project::complete(moved));
    }

    TEST_CASE("a terrain and its edit layers copied together: the copy's layers name the copy")
    {
        Project project("VertexForge_VK1902_BothTerrain");
        const fs::path source = project.addTerrain("island.vfTerrain");
        const fs::path copy = project.dir / "moved" / "island.vfTerrain";
        std::vector<std::string> selection{source.string(), Project::layers(source).string()};
        SUBCASE("the terrain first") {}
        SUBCASE("the layers first") { std::swap(selection[0], selection[1]); }

        CHECK(project.paste(selection, false));
        CHECK((Project::guidOf(copy) != Project::guidOf(source)));
        CHECK(Project::layersGuid(copy) == Project::guidOf(copy).getValue());
        CHECK(Project::layersGuid(source) == Project::guidOf(source).getValue());
    }

    TEST_CASE("VK-1902: the hulls of a mesh that is refused stay with it")
    {
        Project project("VertexForge_VK1902_Refused");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path other = project.dir / "moved" / "crate.vfMesh";
        put(other, "another mesh");
        bool isMove = false;
        SUBCASE("copied") {}
        SUBCASE("moved") { isMove = true; }

        CHECK_FALSE(project.paste({Project::collider(mesh).string(), mesh.string()}, isMove));
        CHECK(Project::complete(mesh));
        CHECK(read(other) == "another mesh");
        CHECK_FALSE(fs::exists(Project::collider(other)));
    }

    TEST_CASE("VK-1902: hulls moved on their own before their mesh are undone one after the other")
    {
        Project project("VertexForge_VK1902_OneByOne");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path moved = project.dir / "moved" / "crate.vfMesh";

        REQUIRE(project.files.moveFile(Project::collider(mesh).string(), Project::collider(moved).string()).success);
        REQUIRE(project.files.moveFile(mesh.string(), moved.string()).success);
        CHECK(Project::complete(moved));

        REQUIRE(project.history->undo()); // the mesh, which takes the hulls beside it back
        REQUIRE(project.history->undo()); // the hulls: nothing left to do
        CHECK(Project::complete(mesh));
        CHECK(Project::gone(moved));
    }

    TEST_CASE("VK-1976: a mesh that cannot move has its .vfmeta back")
    {
        Project project("VertexForge_VK1976_MetaBack");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        const fs::path moved = project.dir / "moved" / "crate.vfMesh";
        const asset::AssetGUID guid = Project::guidOf(mesh);
        {
            const std::ifstream reader(mesh, std::ios::binary); // blocks the rename
            REQUIRE(reader.is_open());
            const auto result = project.files.moveFile(mesh.string(), moved.string());
            CHECK_FALSE(result.success);
            CHECK_FALSE(result.errorMessage.empty());
        }
        CHECK(Project::complete(mesh));
        CHECK((Project::guidOf(mesh) == guid));
        CHECK(Project::gone(moved));
        CHECK_FALSE(project.history->undo()); // nothing moved, so there is no entry
    }

    TEST_CASE("VK-1902: a mesh and its hulls deleted together come back together")
    {
        Project project("VertexForge_VK1902_DeleteBoth");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        fs::path first = mesh;
        fs::path second = Project::collider(mesh);
        SUBCASE("the mesh first") {}
        SUBCASE("the hulls first") { std::swap(first, second); }

        project.history->beginBatch("Delete 2 items");
        CHECK(project.files.deleteFile(first.string()).success);
        CHECK(project.files.deleteFile(second.string()).success);
        project.history->endBatch();
        CHECK(Project::gone(mesh));
        CHECK(project.trash().size() == 3);

        REQUIRE(project.history->undo());
        CHECK(Project::complete(mesh));
        CHECK(project.trash().empty());
    }

    TEST_CASE("VK-1902: hulls that cannot go to the trash or come back are reported")
    {
        Project project("VertexForge_VK1902_Locked");
        const fs::path mesh = project.addMesh("locked_crate.vfMesh");
        const SidecarWarnings warnings;

        SUBCASE("on delete")
        {
            const std::ifstream reader(Project::collider(mesh), std::ios::binary); // blocks the rename
            REQUIRE(reader.is_open());
            CHECK(project.files.deleteFile(mesh.string()).success);
            CHECK_FALSE(fs::exists(mesh));
            CHECK(fs::exists(Project::collider(mesh)));
            CHECK(warnings.about("locked_crate.vfMesh.vfCollider") == 1);

            REQUIRE(project.history->undo());
            CHECK(Project::complete(mesh));
        }
        SUBCASE("on undo and redo")
        {
            REQUIRE(project.files.deleteFile(mesh.string()).success);
            const auto trash = project.trash();
            const auto hulls = std::ranges::find_if(trash, [](const fs::path& path)
            {
                return path.extension() == ".vfCollider";
            });
            REQUIRE(hulls != trash.end());
            {
                const std::ifstream reader(*hulls, std::ios::binary);
                REQUIRE(reader.is_open());
                REQUIRE(project.history->undo());
            }
            CHECK(read(mesh) == "mesh");
            CHECK_FALSE(fs::exists(Project::collider(mesh)));
            CHECK(read(*hulls) == "hulls");
            CHECK(warnings.about("locked_crate.vfMesh.vfCollider") == 1);

            REQUIRE(project.history->redo()); // the hulls are in the trash already
            CHECK(Project::gone(mesh));
            CHECK(warnings.about("locked_crate.vfMesh.vfCollider") == 2);
        }
    }

    TEST_CASE("a folder keeps the sidecars of the files in it")
    {
        Project project("VertexForge_VK1902_Folder");
        const fs::path mesh = project.addMesh("props/crate.vfMesh");
        const fs::path island = project.addTerrain("props/maps/island.vfTerrain");
        const fs::path folder = project.dir / "props";
        const fs::path target = project.dir / "moved" / "props";
        const fs::path otherMesh = target / "crate.vfMesh";
        const fs::path otherIsland = target / "maps" / "island.vfTerrain";
        const asset::AssetGUID meshGuid = Project::guidOf(mesh);
        const asset::AssetGUID islandGuid = Project::guidOf(island);

        SUBCASE("moved")
        {
            REQUIRE(project.files.moveFile(folder.string(), (project.dir / "moved").string()).success);
            CHECK(Project::complete(otherMesh));
            CHECK((Project::guidOf(otherMesh) == meshGuid));
            CHECK(Project::layersGuid(otherIsland) == islandGuid.getValue());

            REQUIRE(project.history->undo());
            CHECK(Project::complete(mesh));
            CHECK_FALSE(fs::exists(target));
        }
        SUBCASE("deleted")
        {
            REQUIRE(project.files.deleteFile(folder.string()).success);
            CHECK_FALSE(fs::exists(folder));

            REQUIRE(project.history->undo());
            CHECK(Project::complete(mesh));
            CHECK(Project::layersGuid(island) == islandGuid.getValue());
        }
        SUBCASE("copied: every copy is an asset of its own")
        {
            REQUIRE(project.files.copyFile(folder.string(), (project.dir / "moved").string()).success);
            CHECK(Project::complete(otherMesh));
            const asset::AssetGUID meshCopy = Project::guidOf(otherMesh);
            const asset::AssetGUID islandCopy = Project::guidOf(otherIsland);
            CHECK((meshCopy != meshGuid));
            CHECK((islandCopy != islandGuid));
            CHECK((meshCopy != islandCopy));
            CHECK(Project::layersGuid(otherIsland) == islandCopy.getValue());

            CHECK((Project::guidOf(mesh) == meshGuid));
            CHECK(Project::layersGuid(island) == islandGuid.getValue());

            REQUIRE(project.history->undo());
            CHECK_FALSE(fs::exists(target));
            CHECK(Project::complete(mesh));

            REQUIRE(project.history->redo()); // the same GUIDs: later commands may name them
            CHECK((Project::guidOf(otherMesh) == meshCopy));
            CHECK((Project::guidOf(otherIsland) == islandCopy));
            CHECK(Project::layersGuid(otherIsland) == islandCopy.getValue());
        }
    }

    // Tests does not compile the editor: pinned as source.
    TEST_CASE("VK-1902: paste and drop leave a sidecar to its selected asset")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        std::string code = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine" / "editor" / "fileops" / "AsyncFileOperations.cpp"));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });

        const size_t batch = code.find("voidAsyncFileOperations::executeBatch(");
        const size_t drop = code.find("services::dropSidecarsOfSelectedAssets(sourcePaths);");
        const size_t count = code.find("startNotif.totalOperations=static_cast<uint32_t>(sourcePaths.size());");
        REQUIRE(batch != std::string::npos);
        REQUIRE(drop != std::string::npos);
        REQUIRE(count != std::string::npos);
        CHECK(batch < drop);
        CHECK(drop < count);
    }

    TEST_CASE("a file that is not there is still an error")
    {
        Project project("VertexForge_VK1902_Missing");
        const fs::path mesh = project.addMesh("crate.vfMesh");
        fs::remove(Project::collider(mesh));
        const std::string missing = (project.dir / "none.vfMesh").string();
        const std::string target = (project.dir / "moved").string();

        CHECK_FALSE(project.files.moveFile(missing, target).success);
        CHECK_FALSE(project.files.deleteFile(missing).success);

        // Its mesh is there, so the hulls did not go with it.
        CHECK_FALSE(project.files.moveFile(Project::collider(mesh).string(), target).success);
        CHECK_FALSE(project.files.deleteFile(Project::collider(mesh).string()).success);
    }
}
