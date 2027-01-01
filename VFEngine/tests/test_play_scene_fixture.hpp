#pragma once

#include "test_scene_stubs.hpp"
#include "test_world_inspection_fixture.hpp"

#include "impl/editor/EditorModeServiceImpl.hpp"

// The world service fixture with the REAL EditorModeServiceImpl: Play and Stop with their snapshot, and the path of the
// open scene.
namespace world_test
{
    struct PlaySceneFixture : InspectionFixture
    {
        services::EditorModeServiceImpl mode;

        explicit PlaySceneFixture(const char* directory) : InspectionFixture(directory), mode(sceneGraph)
        {
            test_scene_stubs::stubSceneLoadCommands();
            mode.registerEventHandlers(); // after the stubs: it answers GetCurrentScenePathQuery itself
        }

        // Replaces the open scene with a flat one that holds one entity, and saves it.
        std::string saveFlatScene(const char* file)
        {
            const std::string path = (project / file).string();
            REQUIRE(persistence.newScene());
            createEntity("FromFile", glm::vec3(0.0f));
            REQUIRE(persistence.saveScene(path));
            return path;
        }

        void open(const std::string& path)
        {
            REQUIRE(persistence.loadScene(path));
            persistence.update();
            REQUIRE(currentScene() == path);
        }

        void play() { mode.setMode(services::EditorMode::Play); }

        void stop()
        {
            mode.setMode(services::EditorMode::Edit);
            persistence.update();
        }

        static std::string currentScene()
        {
            return events::EventDispatcher::instance().query(events::scene::GetCurrentScenePathQuery{});
        }

        bool saveSceneCommand(const char* file, bool withWorld = true)
        {
            events::scene::SaveSceneCommand command;
            command.filePath = (project / file).string();
            command.withWorld = withWorld;
            return events::EventDispatcher::instance().execute(command);
        }

        static float savedPositionX(const std::string& sectorFile, uint64_t uuid)
        {
            return savedEntity(sectorFile, uuid).at("transform").at("position").at(0).get<float>();
        }
    };
}
