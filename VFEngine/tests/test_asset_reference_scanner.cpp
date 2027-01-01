#include <doctest.h>
#include <asset/AssetExtensions.hpp>
#include <asset/AssetReferenceScanner.hpp>
#include <print/Log.hpp>
#include <resource/AtomicFileWriter.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// AssetReferenceScanner over real files. What a path becomes is in test_path_move_rules.cpp. Without a running JobSystem
// the scan runs on the calling thread, with one also on its workers.
namespace
{
    namespace fs = std::filesystem;
    using asset::PathMove;

    struct TempTree
    {
        fs::path root;

        explicit TempTree(const std::string& name) : root(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root);
        }
        ~TempTree()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
        TempTree(const TempTree&) = delete;
        TempTree& operator=(const TempTree&) = delete;

        std::string path(const std::string& name) const { return (root / name).generic_string(); }

        fs::path write(const std::string& name, const std::string& content) const
        {
            const fs::path file = (root / name).make_preferred();
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << content;
            return file;
        }

        // As the scanner writes it.
        fs::path write(const std::string& name, const nlohmann::ordered_json& content) const
        {
            std::string text;
            for (const char c : content.dump(2))
                text += c == '\n' ? std::string("\r\n") : std::string(1, c);
            return write(name, text);
        }

        asset::ReferenceScanResult move(const std::string& from, const std::string& to) const
        {
            const std::vector<PathMove> moves{{path(from), path(to)}};
            return asset::AssetReferenceScanner::updateReferences(moves, {path(""), {path("")}, path("scripts")});
        }
    };

    std::string read(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    std::string backSlashes(std::string path)
    {
        std::ranges::replace(path, '/', '\\');
        return path;
    }

    size_t errorsSince(int64_t start)
    {
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        return static_cast<size_t>(std::ranges::count_if(util::imguiConsoleBuffer, [start](const auto& line)
        {
            return static_cast<int64_t>(line.sequenceNumber) >= start &&
                   line.message.find("may still have the old path") != std::string::npos;
        }));
    }
}

TEST_SUITE("AssetReferenceScanner")
{
    TEST_CASE("updateReferences rewrites paths and preserves slash style")
    {
        const TempTree tree("vf_refscan_update");
        const std::string oldPath = tree.path("textures/old.vfimage");
        const std::string newPath = tree.path("textures/moved/new.vfimage");

        const fs::path forward = tree.write("materials/fwd.vfmat", {{"albedoTextureRefPath", oldPath}});
        const fs::path backward = tree.write("materials/back.vfmat", {{"albedoTextureRefPath", backSlashes(oldPath)}});
        const fs::path scene = tree.write("scenes/main.vfscene", nlohmann::ordered_json{
            {"entities", {{{"meshRefPath", oldPath}, {"name", "old.vfimage of the wall"}}}}});
        const fs::path other = tree.write("materials/other.vfmat", {{"albedoTextureRefPath", "somewhere/else.vfimage"}});
        const std::string otherBefore = read(other);

        const auto result = tree.move("textures/old.vfimage", "textures/moved/new.vfimage");
        CHECK(result.updatedFiles.size() == 3);
        CHECK(result.failedFiles.empty());
        CHECK(nlohmann::json::parse(read(forward))["albedoTextureRefPath"] == newPath);
        CHECK(nlohmann::json::parse(read(backward))["albedoTextureRefPath"] == backSlashes(newPath));
        CHECK(nlohmann::json::parse(read(scene))["entities"][0]["meshRefPath"] == newPath);
        CHECK(nlohmann::json::parse(read(scene))["entities"][0]["name"] == "old.vfimage of the wall");
        CHECK(read(other) == otherBefore);
    }

    // The undo of a move updates the references back, so it must end where the move began.
    TEST_CASE("updateReferences there and back again leaves the files as they were")
    {
        const TempTree tree("vf_refscan_round_trip");
        const fs::path material = tree.write("materials/wall.vfmat", nlohmann::ordered_json{
            {"zebra", 1}, {"albedoTextureRefPath", backSlashes(tree.path("textures/old.vfimage"))}, {"roughness", 0.1}});
        const fs::path world = tree.write("main.vfWorld", {{"path", "textures/old.vfimage"}});
        const std::string materialBefore = read(material);
        const std::string worldBefore = read(world);

        std::string from = "textures/old.vfimage";
        std::string to = "textures/new.vfimage";
        SUBCASE("a file") {}
        SUBCASE("a folder")
        {
            from = "textures";
            to = "art/textures";
        }

        CHECK(tree.move(from, to).updatedFiles.size() == 2);
        CHECK(read(material) != materialBefore);
        CHECK(read(world) != worldBefore);
        CHECK(tree.move(to, from).updatedFiles.size() == 2);
        CHECK(read(material) == materialBefore);
        CHECK(read(world) == worldBefore);
    }

    // A new kind of container is covered as soon as the registry knows it.
    TEST_CASE("VK-1970: a moved folder updates every kind of container")
    {
        const TempTree tree("vf_refscan_containers");
        std::vector<std::string> extensions(asset::extensions::jsonContainerExtensions().begin(),
                                            asset::extensions::jsonContainerExtensions().end());
        for (const char* expected : {".vfscene", ".vfsettings", ".vfvfxsequence", ".vftheme", ".vfbehaviortree",
                                     ".vfinputmapping", ".vfrig", ".vfretarget", ".vfworld"})
            CHECK_MESSAGE(std::ranges::find(extensions, expected) != extensions.end(), expected);

        for (const std::string& extension : extensions)
            tree.write("holders/file" + extension, nlohmann::ordered_json{
                {"someRefPath", tree.path("props/deep/a.vfMesh")}, {"list", {"props/b.vfImage"}}});

        CHECK(tree.move("props", "assets/props").updatedFiles.size() == extensions.size());
        for (const std::string& extension : extensions)
        {
            CAPTURE(extension);
            const auto content = nlohmann::json::parse(read(tree.root / ("holders/file" + extension)));
            CHECK(content["someRefPath"] == tree.path("assets/props/deep/a.vfMesh"));
            CHECK(content["list"][0] == "assets/props/b.vfImage");
        }
    }

    TEST_CASE("VK-1970: a scene that moved still finds its settings and its terrain")
    {
        const TempTree tree("vf_refscan_scene");
        const nlohmann::ordered_json content{{"settingsRefPath", "main.vfSettings"},
                                             {"terrainRefPath", "../land/hills.vfTerrain"}};
        const fs::path scene = tree.write("levels/first/main.vfScene", content); // where it is now
        const std::string neighbour = read(tree.write("scenes/other.vfScene", content));

        CHECK(tree.move("scenes/main.vfScene", "levels/first/main.vfScene").updatedFiles.size() == 1);
        const auto moved = nlohmann::json::parse(read(scene));
        CHECK(moved["settingsRefPath"] == "../../scenes/main.vfSettings");
        CHECK(moved["terrainRefPath"] == "../../land/hills.vfTerrain");
        CHECK(read(tree.root / "scenes/other.vfScene") == neighbour);
    }

    TEST_CASE("VK-1970: files that cannot be updated are named in one error")
    {
        const TempTree tree("vf_refscan_failures");
        tree.write("broken.vfmat", std::string("{ \"a\": \"props/a.vfMesh\""));
        const fs::path held = tree.write("held.vfmat", {{"meshRefPath", "props/a.vfMesh"}});
        tree.write("fine.vfmat", {{"meshRefPath", "props/a.vfMesh"}});
        tree.write("unrelated.vfmat", std::string("not json"));

        const int64_t start = static_cast<int64_t>(util::logSequenceCounter.load());
        const std::ifstream reader(held, std::ios::binary); // blocks the replacement
        REQUIRE(reader.is_open());
        const auto result = tree.move("props", "assets");
        const auto names = [](const std::vector<std::string>& files)
        {
            std::vector<std::string> sorted;
            for (const std::string& file : files)
                sorted.push_back(fs::path(file).filename().string());
            std::ranges::sort(sorted);
            return sorted;
        };
        CHECK(names(result.updatedFiles) == std::vector<std::string>{"fine.vfmat"});
        CHECK(names(result.failedFiles) == std::vector<std::string>{"broken.vfmat", "held.vfmat"});
        CHECK(errorsSince(start) == 1);
    }

    TEST_CASE("VK-1970: a scene that is saved while the scan writes its file keeps the edit")
    {
        const TempTree tree("vf_refscan_saved_meanwhile");
        const fs::path scene = tree.write("main.vfscene", {{"meshRefPath", "props/a.vfMesh"}, {"entities", 1}});

        // The scan waits for this handle right before it replaces the file.
        std::fstream save(scene, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(save.is_open());
        std::thread user([&]
        {
            const auto isTemp = [](const fs::directory_entry& entry)
            {
                return entry.path().filename().string().find("main.vfscene.") != std::string::npos;
            };
            const auto start = std::chrono::steady_clock::now();
            std::error_code ec;
            while (std::ranges::none_of(fs::directory_iterator(tree.root, ec), isTemp) &&
                   std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
                std::this_thread::yield();
            save << "{\"meshRefPath\": \"props/a.vfMesh\", \"entities\": 2}               ";
            save.close();
        });
        const auto result = tree.move("props", "assets");
        user.join();

        CHECK(result.updatedFiles.size() == 1);
        CHECK(result.failedFiles.empty());
        CHECK(nlohmann::json::parse(read(scene)) == nlohmann::json{{"meshRefPath", "assets/a.vfMesh"}, {"entities", 2}});
    }

    TEST_CASE("VK-1970: a scene that is saved at its new place has its own relative paths already")
    {
        const TempTree tree("vf_refscan_saved_after_move");
        tree.write("scenes/hills.vfTerrain", std::string("terrain"));
        const nlohmann::ordered_json before{{"terrainRefPath", "hills.vfTerrain"}};
        const nlohmann::ordered_json after{{"terrainRefPath", "../../scenes/hills.vfTerrain"}};
        bool savedSince = false;
        SUBCASE("saved before") {}
        SUBCASE("saved since") { savedSince = true; }
        const fs::path scene = tree.write("levels/all/main.vfscene", savedSince ? after : before);

        asset::ReferenceSearch search{tree.path(""), {tree.path("")}, tree.path("scripts")};
        search.movedAt = fs::last_write_time(scene) + (savedSince ? -1 : 1) * std::chrono::seconds(1);
        const std::vector<PathMove> moves{{tree.path("scenes/main.vfscene"), tree.path("levels/all/main.vfscene")}};
        asset::AssetReferenceScanner::updateReferences(moves, search);
        CHECK(nlohmann::ordered_json::parse(read(scene)) == after);
    }

    // It read every file first and wrote them at the end: seconds in a large project.
    TEST_CASE("VK-1970: a scene that is saved while the scan is at other files keeps the edit")
    {
        const TempTree tree("vf_refscan_saved_during_scan");
        for (int i = 0; i < 300; ++i)
            tree.write("m/" + std::to_string(1000 + i) + ".vfmat", {{"meshRefPath", "props/a.vfMesh"}});
        const fs::path scene = tree.write("z/main.vfscene", {{"meshRefPath", "props/a.vfMesh"}, {"entities", 1}});
        const fs::path first = (tree.root / "m/1000.vfmat").make_preferred();

        std::atomic<bool> saved = false;
        std::thread user([&]
        {
            const auto start = std::chrono::steady_clock::now();
            while (read(first).find("assets") == std::string::npos &&
                   std::chrono::steady_clock::now() - start < std::chrono::seconds(20))
                std::this_thread::yield();
            std::string error;
            saved = resource::writeTextFileAtomically(scene, "{\"meshRefPath\": \"props/a.vfMesh\", \"entities\": 2}", error);
        });
        const auto result = tree.move("props", "assets");
        user.join();

        CHECK(saved);
        CHECK(result.failedFiles.empty());
        CHECK(nlohmann::json::parse(read(scene))["entities"] == 2);
    }

    // VK-1684: the editor's Play-mode saves live in <project>/.vertexforge/saves; a saved scene there is no project
    // asset, so a rename must not rewrite it.
    TEST_CASE("updateReferences skips the editor's .vertexforge folder")
    {
        const TempTree tree("vf_refscan_state_folder");
        tree.write("scenes/main.vfscene", {{"texture", "textures/wood.vfimage"}});
        const fs::path saved =
            tree.write(".vertexforge/saves/slot1/scene.vfscene", {{"texture", "textures/wood.vfimage"}});
        const std::string before = read(saved);

        CHECK(tree.move("textures", "art").updatedFiles.size() == 1);
        CHECK(read(saved) == before);
    }
}
