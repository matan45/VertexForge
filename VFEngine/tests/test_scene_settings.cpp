#include <doctest.h>
#include <serialization/SceneSerialization.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <events/EventDispatcher.hpp>
#include <events/world/WorldSectorEvents.hpp>
#include <impl/scene/ScenePersistenceService.hpp>
#include <print/Log.hpp>
#include <nlohmann/json.hpp>

#include "test_repo_scan_helpers.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace
{
    namespace fs = std::filesystem;
    using json = nlohmann::json;

    fs::path testRoot()
    {
        return fs::temp_directory_path() / "vf_scene_settings_tests";
    }

    json readJson(const fs::path& path)
    {
        std::ifstream file(path);
        REQUIRE(file.is_open());
        json j;
        file >> j;
        return j;
    }

    void resetTestRoot()
    {
        std::error_code ec;
        fs::remove_all(testRoot(), ec);
        fs::create_directories(testRoot(), ec);
        asset::AssetDatabase::instance().clear();
    }

    std::map<std::string, std::string> filesInTestRoot()
    {
        std::map<std::string, std::string> files;
        for (const auto& entry : fs::directory_iterator(testRoot()))
            files[entry.path().filename().string()] = repo_scan::readFile(entry.path());
        return files;
    }

    constexpr auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;

    std::vector<std::string> errorsSince(uint64_t since)
    {
        std::vector<std::string> errors;
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        for (const util::LogEntry& entry : util::imguiConsoleBuffer)
        {
            if (entry.sequenceNumber >= since && entry.level == util::LogLevel::Error)
                errors.push_back(entry.message);
        }
        return errors;
    }
}

TEST_SUITE("SceneSettingsSerialization")
{
    TEST_CASE("saveScene writes linked vfSettings asset and metadata")
    {
        resetTestRoot();

        scene::SceneGraphSystem sceneGraph;
        auto physics = types::PhysicsSettings::createDefault();
        physics.gravityScale = 2.5f;
        sceneGraph.setPhysicsSettings(physics);

        auto audio = types::AudioSettings::createDefault();
        audio.masterVolume = 0.35f;
        audio.enableHrtf = true; // VK-1508
        sceneGraph.setAudioSettings(audio);

        auto render = types::RenderSettings::createDefault();
        render.shadows.enabled = false;
        render.terrain.detailMaps = true;
        sceneGraph.setRenderSettings(render);
        sceneGraph.setInputMappingPath("config/input.vfInputMapping");

        fs::path scenePath = testRoot() / "TestScene.vfScene";
        CHECK(serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string()));

        fs::path settingsPath = testRoot() / "TestScene.vfSettings";
        fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(settingsPath);

        CHECK(fs::exists(scenePath));
        CHECK(fs::exists(settingsPath));
        CHECK(fs::exists(metaPath));

        auto sceneJson = readJson(scenePath);
        CHECK(sceneJson.contains("settingsRef"));
        CHECK(sceneJson.contains("settingsRefPath"));
        CHECK(sceneJson["settingsRefPath"].get<std::string>() == "TestScene.vfSettings");
        CHECK_FALSE(sceneJson.contains("physicsSettings"));
        CHECK_FALSE(sceneJson.contains("audioSettings"));
        CHECK_FALSE(sceneJson.contains("renderSettings"));

        auto settingsJson = readJson(settingsPath);
        CHECK(settingsJson["physicsSettings"]["gravityScale"].get<float>() == doctest::Approx(2.5f));
        CHECK(settingsJson["audioSettings"]["listener"]["masterVolume"].get<float>() == doctest::Approx(0.35f));
        CHECK(settingsJson["audioSettings"]["listener"]["enableHrtf"].get<bool>() == true); // VK-1508
        CHECK(settingsJson["renderSettings"]["shadows"]["enabled"].get<bool>() == false);
        CHECK(settingsJson["renderSettings"]["terrain"]["detailMaps"].get<bool>() == true);
        CHECK(settingsJson["inputMapping"].get<std::string>() == "config/input.vfInputMapping");

        auto meta = asset::AssetMetadataSerializer::load(metaPath);
        REQUIRE(meta.has_value());
        CHECK(meta->guid.toString() == sceneJson["settingsRef"].get<std::string>());
        CHECK(meta->type == resource::AssetType::Scene);
    }

    TEST_CASE("VK-1991: a scene and its settings are replaced together or not at all")
    {
        resetTestRoot();
        const fs::path scenePath = testRoot() / "Level.vfScene";
        const auto save = [&scenePath](float gravityScale)
        {
            scene::SceneGraphSystem sceneGraph;
            auto physics = types::PhysicsSettings::createDefault();
            physics.gravityScale = gravityScale;
            sceneGraph.setPhysicsSettings(physics);
            scene::Entity entity("gravity " + std::to_string(gravityScale));
            sceneGraph.addChild(sceneGraph.GetRoot(), entity);
            return serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string());
        };

        const char* blocked = nullptr;
        bool savedBefore = true;
        SUBCASE("a read-only scene") { blocked = "Level.vfScene"; }
        SUBCASE("read-only settings") { blocked = "Level.vfSettings"; }
        SUBCASE("a new scene beside read-only settings")
        {
            blocked = "Level.vfSettings";
            savedBefore = false;
        }

        if (savedBefore)
            REQUIRE(save(2.0f));
        else
            std::ofstream(testRoot() / blocked, std::ios::binary) << "{}";
        const auto before = filesInTestRoot();

        fs::permissions(testRoot() / blocked, allWrite, fs::perm_options::remove);
        const uint64_t since = util::logSequenceCounter.load();
        const bool saved = save(3.0f);
        fs::permissions(testRoot() / blocked, allWrite, fs::perm_options::add);

        CHECK_FALSE(saved);
        CHECK(filesInTestRoot() == before); // no temporary file either
        const std::vector<std::string> errors = errorsSince(since);
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].find("its files on disk stay as they are") != std::string::npos);
        CHECK(errors[0].find(blocked) != std::string::npos);

        CHECK(save(3.0f));
        const auto after = filesInTestRoot();
        CHECK(after.size() == 3);
        CHECK(after.at("Level.vfScene").find("gravity 3") != std::string::npos);
        CHECK(readJson(testRoot() / "Level.vfSettings")["physicsSettings"]["gravityScale"].get<float>() ==
              doctest::Approx(3.0f));
    }

    // VK-1950: in World mode the scene file is written before the world files, and again after them.
    TEST_CASE("VK-1991: a scene file that cannot be written again after the world does not hide that the world is saved")
    {
        namespace world = events::world;
        resetTestRoot();
        const fs::path scenePath = testRoot() / "Level.vfScene";
        bool worldSaved = true;
        SUBCASE("the world is saved") {}
        SUBCASE("the world is not saved either") { worldSaved = false; }

        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        dispatcher.registerCommandHandler<world::PrepareSceneFileCommand>(
            [](const world::PrepareSceneFileCommand&) { return std::unordered_set<uint64_t>{}; });
        dispatcher.registerCommandHandler<world::WriteWorldFilesCommand>(
            [&](const world::WriteWorldFilesCommand&)
            {
                fs::permissions(scenePath, allWrite, fs::perm_options::remove);
                return world::WorldFilesResult{worldSaved, {17}};
            });
        services::ScenePersistenceService persistence(std::make_shared<scene::SceneGraphSystem>(), nullptr);

        const uint64_t since = util::logSequenceCounter.load();
        const bool saved = persistence.saveScene(scenePath.string(), true);
        fs::permissions(scenePath, allWrite, fs::perm_options::add);
        dispatcher.clear();

        CHECK_FALSE(saved);
        const std::vector<std::string> errors = errorsSince(since);
        REQUIRE(errors.size() == (worldSaved ? 2 : 1));
        CHECK(errors[0].find("its files on disk stay as they are") != std::string::npos);
        CHECK(errors[0].find("Level.vfScene") != std::string::npos);
        if (worldSaved)
        {
            CHECK(errors[1].find("The world is saved, but the scene file") != std::string::npos);
            CHECK(errors[1].find("Level.vfScene") != std::string::npos);
        }
    }

    TEST_CASE("VK-1976: a scene save keeps what the .vfmeta of its settings holds, and a copy takes no GUID")
    {
        resetTestRoot();
        auto& db = asset::AssetDatabase::instance();
        scene::SceneGraphSystem sceneGraph;
        const fs::path scenePath = testRoot() / "First.vfScene";
        const fs::path settingsPath = testRoot() / "First.vfSettings";
        const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(settingsPath);
        REQUIRE(serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string()));

        auto metadata = asset::AssetMetadataSerializer::load(metaPath);
        REQUIRE(metadata.has_value());
        const asset::AssetGUID dependency = asset::AssetGUID::generate();
        metadata->dependencies = {dependency};
        REQUIRE(asset::AssetMetadataSerializer::save(*metadata, metaPath));
        REQUIRE(serialization::SceneSerialization::saveScene(sceneGraph, scenePath.string()));
        const auto kept = asset::AssetMetadataSerializer::load(metaPath);
        REQUIRE(kept.has_value());
        CHECK((kept->guid == metadata->guid));
        REQUIRE(kept->dependencies.size() == 1);
        CHECK((kept->dependencies[0] == dependency));

        // Copied outside the editor, with the GUID of the original.
        const fs::path copy = testRoot() / "Copy.vfSettings";
        fs::copy_file(settingsPath, copy);
        fs::copy_file(metaPath, asset::AssetMetadataSerializer::getMetaPath(copy));
        REQUIRE(serialization::SceneSerialization::saveScene(sceneGraph, (testRoot() / "Copy.vfScene").string()));
        const auto owner = db.getPath(metadata->guid);
        REQUIRE(owner.has_value());
        CHECK(fs::path(*owner).filename() == "First.vfSettings");
    }

    TEST_CASE("loadScene reads settings through asset ref path fallback")
    {
        resetTestRoot();

        scene::SceneGraphSystem source;
        auto physics = types::PhysicsSettings::createDefault();
        physics.gravityScale = 3.0f;
        source.setPhysicsSettings(physics);

        auto audio = types::AudioSettings::createDefault();
        audio.masterVolume = 0.2f;
        audio.enableHrtf = true; // VK-1508
        source.setAudioSettings(audio);

        auto render = types::RenderSettings::createDefault();
        render.distanceCulling.enabled = true;
        render.distanceCulling.foliageDensityScale = 0.4f; // VK-1582
        render.terrain.detailMaps = true;
        source.setRenderSettings(render);

        fs::path scenePath = testRoot() / "RoundTrip.vfScene";
        REQUIRE(serialization::SceneSerialization::saveScene(source, scenePath.string()));

        asset::AssetDatabase::instance().clear();

        scene::SceneGraphSystem loaded;
        CHECK(serialization::SceneSerialization::loadSceneInto(scenePath.string(), loaded));
        CHECK(loaded.getPhysicsSettings().gravityScale == doctest::Approx(3.0f));
        CHECK(loaded.getAudioSettings().masterVolume == doctest::Approx(0.2f));
        CHECK(loaded.getAudioSettings().enableHrtf == true); // VK-1508
        CHECK(loaded.getRenderSettings().distanceCulling.enabled);
        CHECK(loaded.getRenderSettings().distanceCulling.foliageDensityScale == doctest::Approx(0.4f)); // VK-1582
        CHECK(loaded.getRenderSettings().terrain.detailMaps);
    }

    TEST_CASE("terrain detail maps false round-trips explicitly")
    {
        resetTestRoot();

        scene::SceneGraphSystem source;
        auto render = types::RenderSettings::createDefault();
        render.terrain.detailMaps = false;
        source.setRenderSettings(render);

        const fs::path scenePath = testRoot() / "DetailMapsOff.vfScene";
        REQUIRE(serialization::SceneSerialization::saveScene(source, scenePath.string()));

        const auto settingsJson = readJson(testRoot() / "DetailMapsOff.vfSettings");
        REQUIRE(settingsJson["renderSettings"]["terrain"]["detailMaps"].is_boolean());
        CHECK_FALSE(settingsJson["renderSettings"]["terrain"]["detailMaps"].get<bool>());

        asset::AssetDatabase::instance().clear();
        scene::SceneGraphSystem loaded;
        REQUIRE(serialization::SceneSerialization::loadSceneInto(scenePath.string(), loaded));
        CHECK_FALSE(loaded.getRenderSettings().terrain.detailMaps);
    }

    TEST_CASE("loadScene falls back to defaults when settings asset ref is missing")
    {
        resetTestRoot();

        fs::path scenePath = testRoot() / "MissingSettings.vfScene";
        json sceneJson;
        sceneJson["version"] = "1.0";
        sceneJson["root"] = {
            {"name", "Root"},
            {"isActive", true},
            {"components", json::object()},
            {"children", json::array()}
        };

        std::ofstream file(scenePath);
        REQUIRE(file.is_open());
        file << sceneJson.dump(2);
        file.close();

        scene::SceneGraphSystem sceneGraph;
        CHECK(serialization::SceneSerialization::loadSceneInto(scenePath.string(), sceneGraph));
        CHECK(sceneGraph.getPhysicsSettings().gravityScale ==
              doctest::Approx(types::PhysicsSettings::createDefault().gravityScale));
        // VK-1610: detail maps default to ALLOWED. That is not the same as "compiled in" - the
        // TERRAIN_DETAIL_MAPS permutation is derived from the terrain material, so a scene that
        // never opts out still pays nothing until a layer actually carries a normal/emission map.
        CHECK(sceneGraph.getRenderSettings().terrain.detailMaps);
    }

    TEST_CASE("loadScene reads legacy inline settings when settingsRef is missing")
    {
        resetTestRoot();

        // Legacy pre-settingsRef format: settings stored at the scene JSON root
        scene::SceneGraphSystem source;
        auto physics = types::PhysicsSettings::createDefault();
        physics.gravityScale = 4.0f;
        source.setPhysicsSettings(physics);

        json sceneJson;
        sceneJson["version"] = "1.0";
        sceneJson["physicsSettings"] = json{{"gravityScale", 4.0f}};
        // Legacy render settings did not carry terrain.detailMaps. VK-1610 flipped that default to
        // "allowed", so such a scene loads as allowed - which is safe precisely because the
        // permutation follows the material: a legacy terrain with no normal maps compiles and
        // renders exactly as before, and keeps the 2-plane RVT layout.
        sceneJson["renderSettings"] = {
            {"terrain", {
                {"enabled", false},
                {"castShadows", false}
            }}
        };
        sceneJson["root"] = {
            {"name", "Root"},
            {"isActive", true},
            {"components", json::object()},
            {"children", json::array()}
        };

        fs::path scenePath = testRoot() / "LegacyInlineSettings.vfScene";
        std::ofstream file(scenePath);
        REQUIRE(file.is_open());
        file << sceneJson.dump(2);
        file.close();

        scene::SceneGraphSystem loaded;
        CHECK(serialization::SceneSerialization::loadSceneInto(scenePath.string(), loaded));
        CHECK(loaded.getPhysicsSettings().gravityScale == doctest::Approx(4.0f));
        CHECK_FALSE(loaded.getRenderSettings().terrain.enabled);
        CHECK(loaded.getRenderSettings().terrain.detailMaps);
    }
}
