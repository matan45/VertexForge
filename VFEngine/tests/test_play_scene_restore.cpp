#include <doctest.h>

#include "test_scene_stubs.hpp"
#include "test_world_service_fixture.hpp"

#include "impl/editor/EditorModeServiceImpl.hpp"

// VK-1889: Play, a script that loads another scene, Stop: with the real EditorModeServiceImpl,
// ScenePersistenceService and WorldSectorServiceImpl. Stop must bring back the edited scene under its own
// file path, because Save Scene writes to that path, and the entities the edited world has not saved yet.

namespace
{
    using services::EditorMode;

    struct PlaySceneFixture : world_test::WorldServiceFixture
    {
        services::EditorModeServiceImpl mode;

        explicit PlaySceneFixture(const char* directory) : WorldServiceFixture(directory), mode(sceneGraph)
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

        void stop()
        {
            mode.setMode(EditorMode::Edit);
            persistence.update();
        }

        static std::string currentScene()
        {
            return events::EventDispatcher::instance().query(events::scene::GetCurrentScenePathQuery{});
        }
    };
}

TEST_SUITE("PlaySceneRestore")
{
    TEST_CASE("VK-1889: Stop restores the edited scene under its own path after a script loaded another one")
    {
        PlaySceneFixture f("VertexForge_VK1889_Path");
        const std::string other = f.saveFlatScene("Other.vfScene");
        f.writeOtherWorld(); // the world beside that scene: a loaded path opens it by name

        std::string edited;
        SUBCASE("a scene from a file")
        {
            edited = f.saveFlatScene("Level.vfScene");
            f.open(edited);
        }
        SUBCASE("a scene that was never saved") { REQUIRE(f.persistence.newScene()); }
        REQUIRE(f.currentScene() == edited);
        const uint64_t unsaved = f.uuidOf(f.createEntity("Unsaved", glm::vec3(1.0f, 2.0f, 3.0f)));

        f.mode.setMode(EditorMode::Play);
        f.open(other);
        REQUIRE_FALSE(f.alive(unsaved));
        REQUIRE(f.worldService.isWorldMode());

        f.stop();
        CHECK(f.alive(unsaved));
        CHECK(f.currentScene() == edited);
        CHECK_FALSE(f.worldService.isWorldMode()); // the edited scene has no world
    }

    TEST_CASE("VK-1889: the edited world gets its unsaved entities back after a script loaded a flat scene")
    {
        PlaySceneFixture f("VertexForge_VK1889_World");
        const world::SectorCoord dropSector(1, 2);
        const glm::vec3 dropPosition(150.0f, 0.0f, 250.0f);
        const std::string flat = f.saveFlatScene("Flat.vfScene");

        const std::string level = (f.project / "Level.vfScene").string();
        REQUIRE(f.persistence.newScene());
        f.createWorld();
        REQUIRE(f.persistence.saveScene(level));
        f.open(level);
        REQUIRE(f.worldService.isWorldMode());

        const uint64_t assigned = f.uuidOf(f.createEntity("Assigned", dropPosition));
        f.updateFrames(1);
        REQUIRE(f.assigned(assigned));
        const uint64_t queued = f.uuidOf(f.createEntity("Queued", dropPosition));

        f.mode.setMode(EditorMode::Play);
        f.open(flat);
        REQUIRE_FALSE(f.worldService.isWorldMode());
        REQUIRE_FALSE(f.alive(assigned));

        f.stop();
        CHECK(f.currentScene() == level);
        REQUIRE(f.worldService.isWorldMode());
        REQUIRE(f.alive(assigned)); // the snapshot keeps the UUIDs
        REQUIRE(f.alive(queued));
        REQUIRE(f.updateUntil([&] { return f.assigned(assigned) && f.assigned(queued); }));
        f.checkOnlyIn(assigned, dropSector);
        f.checkOnlyIn(queued, dropSector);
    }
}
