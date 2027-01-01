#include <doctest.h>

#include <impl/lifecycle/LivePathRemap.hpp>

#include <string>
#include <vector>

TEST_CASE("VK-1970: the components of a scene follow a moved folder")
{
    entt::registry registry;
    const entt::entity entity = registry.create();
    registry.emplace<components::AdditiveSceneComponent>(entity).scenePath = "C:/game/old/cellar.vfScene";
    registry.emplace<components::PrefabInstanceComponent>(entity).sourcePrefabPath = "old/hut.vfPrefab";
    auto& scripts = registry.emplace<components::ScriptComponent>(entity).scripts;
    scripts.resize(3);
    scripts[0].scriptPath = "C:\\game\\old\\door.mt";
    scripts[1].scriptPath = "old/window.mt";
    scripts[2].scriptPath = "ai/guard.mt"; // starts at the scripts folder
    auto& terrain = registry.emplace<components::TerrainComponent>(entity);
    terrain.heightmapPath = "old/height.vfImage";
    terrain.weightMapPath = "old/weight.vfImage";
    terrain.surfaceMaskPath = "other/mask.vfImage";
    auto& grass = registry.emplace<components::GrassComponent>(entity);
    grass.billboardPalette.resize(2);
    grass.billboardPalette[1].texturePath = "C:/game/old/fern.vfImage";
    grass.scatterProfilePath = "OLD/meadow.vfScatterProfile";
    registry.emplace<components::RoadSplineComponent>(entity).params.roadMaterialPath = "old/mud.vfMat";

    const std::vector<asset::PathMove> moves{{"C:/game/old", "C:/game/new/place"},
                                             {"C:/game/scripts/ai", "C:/game/scripts/brains"}};
    const std::vector<std::string> folders{"C:/game", "C:/game/scripts"};
    services::remapComponentPaths(registry, asset::PathMoveMap(moves), folders);

    CHECK(registry.get<components::AdditiveSceneComponent>(entity).scenePath == "C:/game/new/place/cellar.vfScene");
    CHECK(registry.get<components::PrefabInstanceComponent>(entity).sourcePrefabPath == "new/place/hut.vfPrefab");
    CHECK(scripts[0].scriptPath == "C:\\game\\new\\place\\door.mt");
    CHECK(scripts[1].scriptPath == "new/place/window.mt");
    CHECK(scripts[2].scriptPath == "brains/guard.mt");
    CHECK(terrain.heightmapPath == "new/place/height.vfImage");
    CHECK(terrain.weightMapPath == "new/place/weight.vfImage");
    CHECK(terrain.surfaceMaskPath == "other/mask.vfImage");
    CHECK(grass.billboardPalette[0].texturePath.empty());
    CHECK(grass.billboardPalette[1].texturePath == "C:/game/new/place/fern.vfImage");
    CHECK(grass.scatterProfilePath == "new/place/meadow.vfScatterProfile");
    CHECK(registry.get<components::RoadSplineComponent>(entity).params.roadMaterialPath == "new/place/mud.vfMat");
}
