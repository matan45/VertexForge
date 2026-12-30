#include <doctest.h>
#include <asset/AssetReferenceScanner.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

// ============================================================
// AssetReferenceScanner: find/update round-trips over
// synthetic JSON container assets, including slash-direction
// variants. JobSystem is uninitialized in tests, so scan jobs
// run synchronously at submit time.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    struct TempTree
    {
        fs::path root;

        TempTree(const std::string& name)
        {
            root = fs::temp_directory_path() / name;
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root, ec);
        }

        ~TempTree()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        fs::path writeFile(const std::string& relPath, const std::string& content) const
        {
            // make_preferred so .string() matches directory-iterator output
            // (all backslashes on Windows) instead of mixed separators
            fs::path p = (root / relPath).make_preferred();
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            std::ofstream file(p);
            file << content;
            return p;
        }
    };

    std::string readFile(const fs::path& path)
    {
        std::ifstream file(path);
        std::stringstream buffer;
        buffer << file.rdbuf();
        return buffer.str();
    }

    std::string forwardSlashes(const fs::path& path)
    {
        std::string s = path.string();
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    }

    std::string backSlashes(const fs::path& path)
    {
        std::string s = path.string();
        std::replace(s.begin(), s.end(), '/', '\\');
        return s;
    }

    // Separator-insensitive: scanner results are directory-iterator native
    // strings, expected values come from fs::path composition
    bool contains(const std::vector<std::string>& list, const std::string& value)
    {
        std::string want = value;
        std::replace(want.begin(), want.end(), '\\', '/');
        return std::any_of(list.begin(), list.end(), [&want](std::string item)
        {
            std::replace(item.begin(), item.end(), '\\', '/');
            return item == want;
        });
    }
}

TEST_SUITE("AssetReferenceScanner")
{

TEST_CASE("findReferencingFiles matches forward-slash and backslash references")
{
    TempTree tree("vf_refscan_find");

    fs::path texPath = tree.root / "textures" / "wood.vfimage";
    std::string texFwd = forwardSlashes(texPath);
    std::string texBack = backSlashes(texPath);

    // Real JSON stores backslash paths escaped ("C:\\dir\\file")
    std::string texBackJson = texBack;
    for (size_t pos = 0; (pos = texBackJson.find('\\', pos)) != std::string::npos; pos += 2)
    {
        texBackJson.insert(pos, 1, '\\');
    }

    auto matFwd = tree.writeFile("materials/fwd.vfmat",
        "{ \"albedoTextureRefPath\": \"" + texFwd + "\" }");
    // Raw single-backslash form (legacy/hand-edited files)
    auto matBack = tree.writeFile("materials/back.vfmat",
        "{ \"albedoTextureRefPath\": \"" + texBack + "\" }");
    // JSON-escaped form as nlohmann writes it
    auto matEscaped = tree.writeFile("materials/escaped.vfmat",
        "{ \"albedoTextureRefPath\": \"" + texBackJson + "\" }");
    auto matOther = tree.writeFile("materials/other.vfmat",
        "{ \"albedoTextureRefPath\": \"somewhere/else.vfimage\" }");
    // Non-container extensions are never scanned
    tree.writeFile("textures/wood.vfimage", "binary");

    SUBCASE("forward-slash query")
    {
        auto result = asset::AssetReferenceScanner::findReferencingFiles(texFwd, tree.root.string());
        CHECK(contains(result.referencingFiles, matFwd.string()));
        CHECK(contains(result.referencingFiles, matBack.string()));
        CHECK(contains(result.referencingFiles, matEscaped.string()));
        CHECK_FALSE(contains(result.referencingFiles, matOther.string()));
    }

    SUBCASE("backslash query finds forward-slash content via normalization")
    {
        auto result = asset::AssetReferenceScanner::findReferencingFiles(texBack, tree.root.string());
        CHECK(contains(result.referencingFiles, matFwd.string()));
        CHECK(contains(result.referencingFiles, matBack.string()));
        CHECK(contains(result.referencingFiles, matEscaped.string()));
    }
}

TEST_CASE("updateReferences rewrites paths and preserves slash style")
{
    TempTree tree("vf_refscan_update");

    fs::path oldPath = tree.root / "textures" / "old.vfimage";
    fs::path newPath = tree.root / "textures" / "moved" / "new.vfimage";
    std::string oldFwd = forwardSlashes(oldPath);
    std::string newFwd = forwardSlashes(newPath);
    std::string oldBack = backSlashes(oldPath);
    std::string newBack = backSlashes(newPath);

    // nlohmann re-serializes, so write valid JSON with escaped backslashes
    std::string oldBackJson = oldBack;
    size_t pos = 0;
    while ((pos = oldBackJson.find('\\', pos)) != std::string::npos)
    {
        oldBackJson.insert(pos, 1, '\\');
        pos += 2;
    }

    auto matFwd = tree.writeFile("materials/fwd.vfmat",
        "{ \"albedoTextureRefPath\": \"" + oldFwd + "\" }");
    auto matBack = tree.writeFile("materials/back.vfmat",
        "{ \"albedoTextureRefPath\": \"" + oldBackJson + "\" }");
    auto scene = tree.writeFile("scenes/main.vfscene",
        "{ \"entities\": [ { \"meshRefPath\": \"" + oldFwd + "\" } ] }");
    auto untouched = tree.writeFile("materials/other.vfmat",
        "{ \"albedoTextureRefPath\": \"somewhere/else.vfimage\" }");
    std::string untouchedBefore = readFile(untouched);

    auto result = asset::AssetReferenceScanner::updateReferences(oldFwd, newFwd, tree.root.string());

    CHECK(contains(result.updatedFiles, matFwd.string()));
    CHECK(contains(result.updatedFiles, matBack.string()));
    CHECK(contains(result.updatedFiles, scene.string()));
    CHECK(result.failedFiles.empty());

    // Forward-slash references stay forward-slash
    std::string fwdAfter = readFile(matFwd);
    CHECK(fwdAfter.find(newFwd) != std::string::npos);
    CHECK(fwdAfter.find(oldFwd) == std::string::npos);

    // Backslash references stay backslash (JSON-escaped on disk)
    std::string backAfter = readFile(matBack);
    CHECK(backAfter.find(oldBackJson) == std::string::npos);
    CHECK(backAfter.find("new.vfimage") != std::string::npos);
    CHECK(backAfter.find("\\\\") != std::string::npos);

    // Nested array/object references are updated too
    std::string sceneAfter = readFile(scene);
    CHECK(sceneAfter.find(newFwd) != std::string::npos);

    // Files without the reference are not rewritten
    CHECK(readFile(untouched) == untouchedBefore);
}

// The file operations pass Windows paths. The undo of a move updates the references back, so it must end where the move
// began.
TEST_CASE("updateReferences there and back again leaves the files as they were")
{
    TempTree tree("vf_refscan_round_trip");
    const std::string oldPath = backSlashes(tree.root / "textures" / "old.vfimage");
    const std::string newPath = backSlashes(tree.root / "textures" / "new.vfimage");

    // Written as an update writes them.
    const auto save = [&tree](const char* name, const std::string& reference)
    {
        const nlohmann::json material{{"albedoTextureRefPath", reference}, {"roughness", 0.5}};
        return tree.writeFile(name, material.dump(2));
    };
    const auto matFwd = save("materials/fwd.vfmat", forwardSlashes(oldPath));
    const auto matBack = save("materials/back.vfmat", oldPath);
    const std::string fwdBefore = readFile(matFwd);
    const std::string backBefore = readFile(matBack);

    CHECK(asset::AssetReferenceScanner::updateReferences(oldPath, newPath, tree.root.string()).updatedFiles.size() == 2);
    CHECK(readFile(matFwd).find(forwardSlashes(newPath)) != std::string::npos);
    CHECK(readFile(matBack) != backBefore);

    CHECK(asset::AssetReferenceScanner::updateReferences(newPath, oldPath, tree.root.string()).updatedFiles.size() == 2);
    CHECK(readFile(matFwd) == fwdBefore);
    CHECK(readFile(matBack) == backBefore);
}

// VK-1684: the editor's Play-mode saves live in <project>/.vertexforge/saves; a saved scene there
// is no project asset, so a rename must neither find nor rewrite it.
TEST_CASE("findReferencingFiles skips the editor's .vertexforge folder")
{
    TempTree tree("vf_refscan_state_folder");

    const std::string target = "textures/wood.vfimage";
    auto scene = tree.writeFile("scenes/main.vfscene", "{ \"texture\": \"" + target + "\" }");
    auto saved = tree.writeFile(".vertexforge/saves/slot1/scene.vfscene", "{ \"texture\": \"" + target + "\" }");

    auto result = asset::AssetReferenceScanner::findReferencingFiles(target, tree.root.string());
    CHECK(contains(result.referencingFiles, scene.string()));
    CHECK_FALSE(contains(result.referencingFiles, saved.string()));
    CHECK(result.referencingFiles.size() == 1);
}

}
