#include <doctest.h>

#include <asset/PathMoveRules.hpp>

#include <optional>
#include <string>
#include <vector>

// VK-1970: what a stored path reads after a move, without a disk.
namespace
{
    using asset::PathMove;
    using asset::PathMoveMap;

    asset::ReferenceFolders foldersOf(const std::string& holder)
    {
        return {{"C:/game/content", "C:/game"}, "C:/game/content/scripts", holder, holder};
    }

    const asset::ReferenceFolders inScenes = foldersOf("C:/game/content/scenes");

    std::optional<std::string> moved(const std::vector<PathMove>& moves, const std::string& key,
                                     const std::string& stored, const asset::ReferenceFolders& folders = inScenes)
    {
        return PathMoveMap(moves).movedReference(key, stored, folders);
    }
}

TEST_SUITE("PathMoveRules")
{
    TEST_CASE("VK-1970: a moved folder moves everything below it, and nothing beside it")
    {
        const PathMoveMap map(std::vector<PathMove>{{"C:/game/props", "C:/game/assets/props"}});

        CHECK(map.movedPath("C:/game/props") == "C:/game/assets/props");
        CHECK(map.movedPath("C:/game/props/wood/crate.vfMesh") == "C:/game/assets/props/wood/crate.vfMesh");
        CHECK(map.movedPath("C:\\game\\props\\crate.vfMesh") == "C:/game/assets/props/crate.vfMesh");
        CHECK_FALSE(map.movedPath("C:/game/props2/crate.vfMesh"));
        CHECK_FALSE(map.movedPath("C:/game"));
        CHECK_FALSE(map.movedPath("D:/game/props/crate.vfMesh"));
        CHECK_FALSE(map.movedPath(""));
    }

    TEST_CASE("VK-1970: the innermost move counts")
    {
        const std::vector<PathMove> moves{{"C:/game/a/x.vfMat", "C:/game/t/x.vfMat"}, {"C:/game/a", "C:/game/t/a"}};
        const PathMoveMap map(moves);
        CHECK(map.movedPath("C:/game/a/x.vfMat") == "C:/game/t/x.vfMat");
        CHECK(map.movedPath("C:/game/a/y.vfMat") == "C:/game/t/a/y.vfMat");

        const PathMoveMap back(asset::reversedMoves(moves));
        CHECK(back.movedPath("C:/game/t/x.vfMat") == "C:/game/a/x.vfMat");
        CHECK(back.movedPath("C:/game/t/a/y.vfMat") == "C:/game/a/y.vfMat");
    }

    TEST_CASE("VK-1970: the case of a letter does not hide a reference")
    {
        const std::vector<PathMove> rename{{"C:/game/content/Wood.vfImage", "C:/game/content/wood.vfImage"}};
        CHECK(moved(rename, "albedoTextureRefPath", "c:/Game/content/WOOD.vfimage") == "C:/game/content/wood.vfImage");
        CHECK_FALSE(moved(rename, "albedoTextureRefPath", "C:/game/content/wood.vfImage")); // right already
    }

    TEST_CASE("VK-1970: a reference keeps its form and its slashes")
    {
        const std::vector<PathMove> moves{{"C:/game/content/props", "C:/game/content/assets/props"}};
        CHECK(moved(moves, "meshRefPath", "C:/game/content/props/a.vfMesh") == "C:/game/content/assets/props/a.vfMesh");
        CHECK(moved(moves, "meshRefPath", "C:\\game\\content\\props\\a.vfMesh") ==
              "C:\\game\\content\\assets\\props\\a.vfMesh");
        CHECK(moved(moves, "meshRefPath", "props/a.vfMesh") == "assets/props/a.vfMesh");
        CHECK(moved(moves, "meshRefPath", "props\\a.vfMesh") == "assets\\props\\a.vfMesh");
    }

    TEST_CASE("VK-1970: a relative path starts at the working directory or at the folder of the .vfproj")
    {
        const std::vector<PathMove> moves{{"C:/game/content/props", "C:/game/content/new"}};
        CHECK(moved(moves, "path", "props/a.vfSector") == "new/a.vfSector");
        CHECK(moved(moves, "path", "content/props/a.vfSector") == "content/new/a.vfSector");
        CHECK_FALSE(moved(moves, "path", "other/props/a.vfSector"));

        const std::vector<PathMove> away{{"C:/game/content/props", "C:/game/shared"}};
        CHECK(moved(away, "path", "props/a.vfSector") == "C:/game/shared/a.vfSector");
    }

    TEST_CASE("VK-1970: the terrain and the settings of a scene start at the scene's folder")
    {
        const std::string stored = "../terrain/hills.vfTerrain";

        SUBCASE("the terrain moves")
        {
            const std::vector<PathMove> moves{{"C:/game/content/terrain", "C:/game/content/land/terrain"}};
            CHECK(moved(moves, "terrainRefPath", stored) == "../land/terrain/hills.vfTerrain");
        }
        SUBCASE("the scene moves")
        {
            const std::vector<PathMove> moves{{"C:/game/content/scenes/a.vfScene", "C:/game/content/x/y/a.vfScene"}};
            auto folders = inScenes;
            folders.holdingAfter = "C:/game/content/x/y";
            CHECK(moved(moves, "terrainRefPath", stored, folders) == "../../terrain/hills.vfTerrain");
            CHECK(moved(moves, "settingsRefPath", "a.vfSettings", folders) == "../../scenes/a.vfSettings");
        }
        SUBCASE("both move together")
        {
            const std::vector<PathMove> moves{{"C:/game/content", "C:/game/data"}};
            auto folders = inScenes;
            folders.holdingAfter = "C:/game/data/scenes";
            CHECK_FALSE(moved(moves, "terrainRefPath", stored, folders));
        }
        SUBCASE("something else moves")
        {
            const std::vector<PathMove> moves{{"C:/game/content/props", "C:/game/content/new"}};
            CHECK_FALSE(moved(moves, "settingsRefPath", "./a.vfSettings"));
        }
        SUBCASE("another drive")
        {
            const std::vector<PathMove> moves{{"C:/game/content/terrain", "D:/terrain"}};
            CHECK(moved(moves, "terrainRefPath", stored) == "D:/terrain/hills.vfTerrain");
        }
    }

    TEST_CASE("VK-1970: a script starts at the scripts folder in a behavior tree, and at the project in a scene")
    {
        const std::vector<PathMove> moves{{"C:/game/content/scripts/ai", "C:/game/content/scripts/units/ai"}};
        CHECK(moved(moves, "scriptPath", "ai/Attack.mt") == "units/ai/Attack.mt");
        CHECK(moved(moves, "scriptPath", "scripts/ai/Attack.mt") == "scripts/units/ai/Attack.mt");
        CHECK_FALSE(moved(moves, "meshRefPath", "ai/Attack.mt"));
    }

    TEST_CASE("VK-1970: other text stays as it is")
    {
        const std::vector<PathMove> moves{{"C:/game/content/props", "C:/game/content/new"}};
        CHECK_FALSE(moved(moves, "compiledShaderPath", "C:/game/content/props/a.vfshader"));
        CHECK_FALSE(moved(moves, "name", "props"));
        CHECK_FALSE(moved(moves, "tooltip", "See props/a.vfMat\nfor more.vfMat"));
        CHECK_FALSE(moved(moves, "code", "props/" + std::string(1100, 'x') + ".vfMat"));
        CHECK_FALSE(moved(moves, "name", ""));
        CHECK_FALSE(moved({}, "meshRefPath", "props/a.vfMesh"));
    }

    TEST_CASE("VK-1970: a project setting may name any file")
    {
        const std::vector<PathMove> moves{{"C:/game/content/icons", "C:/game/content/art"}};
        const std::vector<std::string> folders{"C:/game/content"};
        CHECK(PathMoveMap(moves).movedText("icons/game.ico", folders) == "art/game.ico");
        CHECK_FALSE(PathMoveMap(moves).movedText("other/game.ico", folders));
        CHECK_FALSE(PathMoveMap(moves).movedText("", folders));
    }

    TEST_CASE("VK-1970: a thousand moves")
    {
        std::vector<PathMove> moves;
        for (int i = 0; i < 1000; ++i)
        {
            const std::string name = std::to_string(i) + ".vfMat";
            moves.push_back({"C:/game/content/a/" + name, "C:/game/content/b/" + name});
        }
        CHECK(moved(moves, "materialRefPath", "a/0.vfMat") == "b/0.vfMat");
        CHECK(moved(moves, "materialRefPath", "a/999.vfMat") == "b/999.vfMat");
        CHECK_FALSE(moved(moves, "materialRefPath", "a/1000.vfMat"));
    }
}
