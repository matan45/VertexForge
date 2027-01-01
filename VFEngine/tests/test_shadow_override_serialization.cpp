#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <components/Components.hpp>
#include <data/EntityConversion.hpp>
#include <impl/scene/ScenePersistenceService.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/BinarySceneSerialization.hpp>
#include <serialization/PrefabSerialization.hpp>
#include <serialization/SceneSerialization.hpp>
#include <world/SectorEntityLoader.hpp>
#include <world/WorldSectorSerialization.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// The shadow settings of one light (ShadowOverrideComponent) were in no file: they were gone after a reload, after Play
// and Stop, in a prefab, in a sector and after the undo of a delete.

namespace
{
    namespace fs = std::filesystem;
    using json = nlohmann::json;
    using components::ShadowOverrideComponent;
    using serialization::SceneSerialization;

    // No value is the default of its field.
    void overrideShadow(scene::Entity& light)
    {
        auto& shadow = light.addOrReplaceComponent<ShadowOverrideComponent>();
        shadow.depthBias = 0.0125f;
        shadow.slopeBias = 1.75f;
        shadow.normalBias = 0.3f;
    }

    void checkShadow(const scene::Entity& light)
    {
        REQUIRE(light.hasComponent<ShadowOverrideComponent>());
        const auto& shadow = light.getComponent<ShadowOverrideComponent>();
        CHECK(shadow.depthBias == 0.0125f);
        CHECK(shadow.slopeBias == 1.75f);
        CHECK(shadow.normalBias == 0.3f);
    }

    scene::Entity childNamed(const scene::Entity& parent, const std::string& name)
    {
        for (const auto& child : parent.getChildren())
        {
            if (child.getName() == name) return child;
        }
        FAIL("no child named ", name);
        return {};
    }

    // Root -> Lamp (spot light with an override), Bulb (point light without one).
    void buildLights(scene::SceneGraphSystem& graph)
    {
        scene::Entity lamp("Lamp");
        lamp.addComponent<components::SpotLightComponent>().castsShadow = true;
        overrideShadow(lamp);
        graph.addChild(graph.GetRoot(), lamp);

        scene::Entity bulb("Bulb");
        bulb.addComponent<components::PointLightComponent>().castsShadow = true;
        graph.addChild(graph.GetRoot(), bulb);
    }

    void checkLights(scene::SceneGraphSystem& graph)
    {
        checkShadow(childNamed(graph.GetRoot(), "Lamp"));
        const scene::Entity bulb = childNamed(graph.GetRoot(), "Bulb");
        CHECK(bulb.hasComponent<components::PointLightComponent>());
        CHECK_FALSE(bulb.hasComponent<ShadowOverrideComponent>());
    }

    struct TestFolder
    {
        fs::path path = fs::temp_directory_path() / "vf_shadow_override_tests";

        TestFolder()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
            fs::create_directories(path, ec);
            asset::AssetDatabase::instance().clear();
        }
        ~TestFolder()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };
}

TEST_SUITE("ShadowOverrideSerialization")
{
    TEST_CASE("a scene file and its binary export keep the shadow settings of a light")
    {
        const TestFolder folder;
        const std::string sceneFile = (folder.path / "Lights.vfScene").string();
        const std::string binaryFile = (folder.path / "Lights.bin").string();
        {
            scene::SceneGraphSystem source;
            buildLights(source);
            REQUIRE(SceneSerialization::saveScene(source, sceneFile));
            source.clearScene();
        }
        REQUIRE(serialization::BinarySceneSerialization::convertJsonToBinary(sceneFile, binaryFile, 0));

        for (const std::string& file : {sceneFile, binaryFile})
        {
            CAPTURE(file);
            scene::SceneGraphSystem loaded;
            REQUIRE(SceneSerialization::loadSceneInto(file, loaded));
            checkLights(loaded);
            loaded.clearScene();
        }
    }

    TEST_CASE("a file without the key loads a light without an override, and a missing field keeps its default")
    {
        scene::SceneGraphSystem graph;
        buildLights(graph);
        json snapshot = SceneSerialization::createSnapshot(graph);
        json& lampJson = snapshot["root"]["children"][0]["components"];
        REQUIRE(lampJson.contains("shadowOverride"));
        CHECK_FALSE(snapshot["root"]["children"][1]["components"].contains("shadowOverride"));

        lampJson["shadowOverride"] = {{"slopeBias", 2.5f}, {"depthBias", "many"}};
        REQUIRE(SceneSerialization::restoreFromSnapshot(snapshot, graph));
        {
            const scene::Entity lamp = childNamed(graph.GetRoot(), "Lamp");
            REQUIRE(lamp.hasComponent<ShadowOverrideComponent>());
            const auto& shadow = lamp.getComponent<ShadowOverrideComponent>();
            const ShadowOverrideComponent defaults;
            CHECK(shadow.slopeBias == 2.5f);
            CHECK(shadow.depthBias == defaults.depthBias);
            CHECK(shadow.normalBias == defaults.normalBias);
        }

        lampJson.erase("shadowOverride");
        REQUIRE(SceneSerialization::restoreFromSnapshot(snapshot, graph));
        const scene::Entity lamp = childNamed(graph.GetRoot(), "Lamp");
        CHECK(lamp.hasComponent<components::SpotLightComponent>());
        CHECK_FALSE(lamp.hasComponent<ShadowOverrideComponent>());
        graph.clearScene();
    }

    TEST_CASE("VK-1965: an old scene with the removed settings loads, and a save drops them")
    {
        scene::SceneGraphSystem graph;
        buildLights(graph);
        json snapshot = SceneSerialization::createSnapshot(graph);
        json& shadow = snapshot["root"]["children"][0]["components"]["shadowOverride"];
        shadow["maxPages"] = 6;
        shadow["softShadows"] = true;
        shadow["hasSoftShadowOverride"] = true;

        REQUIRE(SceneSerialization::restoreFromSnapshot(snapshot, graph));
        checkLights(graph);
        const json saved = SceneSerialization::createSnapshot(graph)["root"]["children"][0]["components"]["shadowOverride"];
        CHECK(saved.size() == 3);
        CHECK_FALSE(saved.contains("maxPages"));
        graph.clearScene();
    }

    TEST_CASE("VK-1965: every light takes all three global biases when it is registered")
    {
        // The slope was left out, so the Slope Bias of Render Config did nothing.
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string code = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/graphics/render/lighting/GPULightBufferManagerScene.cpp"));
        for (const std::string line : {"settings.depthBias = shadowSystem->getGlobalDepthBias();",
                                       "settings.slopeBias = shadowSystem->getGlobalSlopeBias();",
                                       "settings.normalBias = shadowSystem->getGlobalNormalBias();"})
        {
            CAPTURE(line);
            int found = 0;
            for (std::size_t at = code.find(line); at != std::string::npos; at = code.find(line, at + line.size())) ++found;
            CHECK(found == 3); // sun, point light, spot light
        }
    }

    TEST_CASE("Stop brings back the shadow settings from before Play")
    {
        scene::SceneGraphSystem graph;
        buildLights(graph);
        const json snapshot = SceneSerialization::createSnapshot(graph);

        childNamed(graph.GetRoot(), "Lamp").removeComponent<ShadowOverrideComponent>();
        scene::Entity bulb = childNamed(graph.GetRoot(), "Bulb");
        overrideShadow(bulb);

        REQUIRE(SceneSerialization::restoreFromSnapshot(snapshot, graph));
        checkLights(graph);
        graph.clearScene();
    }

    TEST_CASE("a prefab keeps the shadow settings of its lights")
    {
        const TestFolder folder;
        const std::string prefabFile = (folder.path / "Lights.vfPrefab").string();
        scene::SceneGraphSystem graph;
        scene::Entity post("Post");
        overrideShadow(post);
        graph.addChild(graph.GetRoot(), post);
        scene::Entity lamp("Lamp");
        lamp.addComponent<components::SpotLightComponent>();
        overrideShadow(lamp);
        graph.addChild(post, lamp);
        REQUIRE(serialization::PrefabSerialization::savePrefab(post, prefabFile));
        graph.clearScene();

        const std::optional<scene::Entity> placed =
            serialization::PrefabSerialization::loadPrefab(prefabFile, graph.GetRoot(), graph);
        REQUIRE(placed.has_value());
        checkShadow(*placed);
        checkShadow(childNamed(*placed, "Lamp"));
        graph.clearScene();
    }

    TEST_CASE("the undo of a delete brings back the shadow settings")
    {
        auto graph = std::make_shared<scene::SceneGraphSystem>();
        buildLights(*graph);
        services::ScenePersistenceService persistence(graph, nullptr);

        // What mcp::undo::EntityLifetimeUndo and a paste do.
        scene::Entity lamp = childNamed(graph->GetRoot(), "Lamp");
        const std::string copy = persistence.copyEntityToJson(services::internal::toHandle(lamp.getHandle()));
        graph->removeEntity(lamp);
        const std::optional<services::EntityHandle> created = persistence.instantiateEntityFromJson(copy, std::nullopt);
        REQUIRE(created.has_value());

        checkShadow(scene::Entity(services::internal::fromHandle(*created)));
        graph->clearScene();
    }

    TEST_CASE("a sector file keeps the shadow settings, and a change of them counts as unsaved")
    {
        using world::WorldSectorSerialization;
        const TestFolder folder;
        const std::string sectorFile = (folder.path / "0_0.vfsector").string();
        const uint64_t uuid = 931240;
        scene::EntityRegistry::init(); // connects the UUID lookup

        scene::SceneGraphSystem graph;
        scene::Entity lamp("Lamp");
        lamp.addOrReplaceComponent<components::UUIDComponent>(uuid);
        lamp.addComponent<components::SpotLightComponent>();
        overrideShadow(lamp);
        graph.addChild(graph.GetRoot(), lamp);

        world::WorldSector sector;
        sector.entityUUIDs = {uuid};
        REQUIRE(WorldSectorSerialization::saveSector(sector, sectorFile));
        const auto saved = WorldSectorSerialization::entityContentHash(lamp.getHandle());
        REQUIRE(saved.has_value());
        CHECK_FALSE(WorldSectorSerialization::entityContentDiffers(lamp.getHandle(), *saved));
        lamp.getComponent<ShadowOverrideComponent>().depthBias = 0.5f;
        CHECK(WorldSectorSerialization::entityContentDiffers(lamp.getHandle(), *saved));
        graph.removeEntity(lamp);
        REQUIRE(scene::EntityRegistry::findByUUID(uuid) == entt::null);

        std::vector<json> entities;
        REQUIRE(WorldSectorSerialization::loadSector(sectorFile, entities));
        REQUIRE(entities.size() == 1);
        std::vector<std::pair<std::string, json>> payload{{"Lamp", entities.front()}};
        world::SectorEntityLoader loader;
        loader.queueSectorLoadFromData(world::kPrimaryGridIndex, {0, 0}, payload);
        loader.flush(graph);

        const entt::entity streamed = scene::EntityRegistry::findByUUID(uuid);
        REQUIRE(streamed != entt::null);
        checkShadow(scene::Entity(streamed));
        graph.clearScene();
    }
}
