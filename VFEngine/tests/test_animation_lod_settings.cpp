#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/SceneSerialization.hpp>
#include <types/RenderSettings.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

// VK-1944: "LOD 3 Max" never had an effect and is gone. A scene saved before that still holds its value.
namespace
{
    namespace fs = std::filesystem;

    // A fresh directory and asset database, removed again when the test ends.
    struct ScratchProject
    {
        fs::path root = fs::temp_directory_path() / "vf_animation_lod_settings";

        ScratchProject()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root, ec);
            asset::AssetDatabase::instance().clear();
        }

        ~ScratchProject()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            asset::AssetDatabase::instance().clear();
        }
    };

    nlohmann::json readJson(const fs::path& path)
    {
        std::ifstream file(path);
        REQUIRE(file.is_open());
        nlohmann::json json;
        file >> json;
        return json;
    }

    void save(const types::RenderSettings& settings, const fs::path& scenePath)
    {
        scene::SceneGraphSystem scene;
        scene.setRenderSettings(settings);
        REQUIRE(serialization::SceneSerialization::saveScene(scene, scenePath.string()));
        asset::AssetDatabase::instance().clear();
    }

    types::RenderSettings load(const fs::path& scenePath)
    {
        scene::SceneGraphSystem scene;
        REQUIRE(serialization::SceneSerialization::loadSceneInto(scenePath.string(), scene));
        asset::AssetDatabase::instance().clear();
        return scene.getRenderSettings();
    }
}

TEST_SUITE("AnimationLODSettings")
{
    TEST_CASE("the animation LOD settings survive a save, and an old lod3Distance is dropped")
    {
        const ScratchProject project;
        const fs::path scenePath = project.root / "lod.vfScene";
        const fs::path settingsPath = project.root / "lod.vfSettings";

        types::RenderSettings settings = types::RenderSettings::createDefault();
        settings.animationLOD.lod0Distance = 11.0f;
        settings.animationLOD.lod1Distance = 22.0f;
        settings.animationLOD.lod2Distance = 33.0f;
        settings.animationLOD.lod1Interval = 3;
        settings.animationLOD.lod2Interval = 9;
        save(settings, scenePath);

        nlohmann::json file = readJson(settingsPath);
        REQUIRE(file.contains("renderSettings"));
        REQUIRE(file["renderSettings"].contains("animationLOD"));
        nlohmann::json& saved = file["renderSettings"]["animationLOD"];
        CHECK(saved.at("lod2Distance") == 33.0f);
        CHECK_FALSE(saved.contains("lod3Distance"));

        saved["lod3Distance"] = 400.0;
        saved["lod0Distance"] = 10.0;
        {
            std::ofstream out(settingsPath, std::ios::trunc);
            out << file.dump(2);
            REQUIRE(out.good());
        }

        const types::RenderSettings loaded = load(scenePath);
        CHECK(loaded.animationLOD.lod0Distance == 10.0f);
        CHECK(loaded.animationLOD.lod1Distance == 22.0f);
        CHECK(loaded.animationLOD.lod2Distance == 33.0f);
        CHECK(loaded.animationLOD.lod0Interval == 1u);
        CHECK(loaded.animationLOD.lod1Interval == 3u);
        CHECK(loaded.animationLOD.lod2Interval == 9u);

        save(loaded, scenePath);
        CHECK_FALSE(readJson(settingsPath).at("renderSettings").at("animationLOD").contains("lod3Distance"));
    }
}
