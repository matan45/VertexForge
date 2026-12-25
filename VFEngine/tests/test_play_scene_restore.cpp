#include <doctest.h>

#include "test_scene_stubs.hpp"
#include "test_world_service_fixture.hpp"

#include "dispatch/MainThreadQueue.hpp"
#include "events/scripting/ScriptingEvents.hpp"
#include "impl/editor/EditorModeServiceImpl.hpp"
#include "protocol/ToolRegistry.hpp"
#include "time/Timer.hpp"
#include "tools/CoreTools.hpp"

#include <chrono>
#include <thread>

// VK-1889: Play, a script that loads another scene, Stop: with the real EditorModeServiceImpl,
// ScenePersistenceService and WorldSectorServiceImpl. Stop must bring back the edited scene under its own
// file path, because Save Scene writes to that path, and everything the edited world has not saved yet.
// Nothing may be saved while the game, or what is left of it until Stop's restore, is the open scene.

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

        bool saveSceneCommand(const char* file)
        {
            events::scene::SaveSceneCommand command;
            command.filePath = (project / file).string();
            return events::EventDispatcher::instance().execute(command);
        }

        static float savedPositionX(const std::string& sectorFile, uint64_t uuid)
        {
            std::vector<nlohmann::json> entities;
            REQUIRE(world::WorldSectorSerialization::loadSector(sectorFile, entities));
            for (const auto& entity : entities)
            {
                if (entity.at("uuid").get<uint64_t>() == uuid)
                    return entity.at("transform").at("position").at(0).get<float>();
            }
            FAIL("the sector file does not hold the entity");
            return 0.0f;
        }
    };

    std::vector<uint64_t> sorted(std::vector<uint64_t> uuids)
    {
        std::sort(uuids.begin(), uuids.end());
        return uuids;
    }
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

    TEST_CASE("Play and Stop keep every unsaved edit of a World mode scene")
    {
        PlaySceneFixture f("VertexForge_PlayWorldEdits");
        const world::SectorCoord origin(0, 0);
        const world::SectorCoord dropSector(1, 2);
        const world::SectorCoord cleanSector(-2, -3);
        const glm::vec3 originPosition(10.0f, 0.0f, 10.0f);
        const glm::vec3 dropPosition(150.0f, 0.0f, 250.0f);
        auto& dispatcher = events::EventDispatcher::instance();

        REQUIRE(f.persistence.newScene());
        f.createWorld();
        const auto moved = f.createEntity("Moved", dropPosition);
        const auto deleted = f.createEntity("Deleted", dropPosition);
        const auto crossing = f.createEntity("Crossing", dropPosition);
        const uint64_t movedUUID = f.uuidOf(moved);
        const uint64_t deletedUUID = f.uuidOf(deleted);
        const uint64_t crossingUUID = f.uuidOf(crossing);
        const uint64_t neighbour = f.uuidOf(f.createEntity("Neighbour", originPosition));
        const uint64_t untouched = f.uuidOf(f.createEntity("Untouched", glm::vec3(-150.0f, 0.0f, -250.0f)));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        REQUIRE_FALSE(f.dirty(dropSector));

        f.moveTo(moved, glm::vec3(160.0f, 0.0f, 260.0f)); // stays in its sector
        REQUIRE(f.deleteEntity(deleted));
        f.moveTo(crossing, originPosition);
        events::world::SetSectorDataLayerCommand layer;
        layer.coord = dropSector;
        layer.layerName = "fog";
        layer.data = {1, 2, 3};
        REQUIRE(dispatcher.execute(layer));
        events::world::SetStreamingConfigCommand streaming;
        streaming.config = dispatcher.query(events::world::GetPersistedStreamingConfigQuery{});
        streaming.config.loadRadius = 3.0f;
        dispatcher.execute(streaming);
        REQUIRE_FALSE(f.dirty(cleanSector));

        f.mode.setMode(EditorMode::Play);
        f.updateFrames(20);
        CHECK(f.alive(movedUUID));
        CHECK_FALSE(f.alive(deletedUUID)); // the sector's file still holds it
        f.moveTo(moved, originPosition); // gameplay
        f.stop();

        REQUIRE(f.worldService.isWorldMode());
        f.checkOnlyIn(movedUUID, dropSector);
        f.checkOnlyIn(crossingUUID, origin);
        f.checkOnlyIn(neighbour, origin);
        f.checkOnlyIn(untouched, cleanSector);
        CHECK_FALSE(f.alive(deletedUUID));
        CHECK(f.dirty(dropSector));
        CHECK(f.dirty(origin));
        CHECK_FALSE(f.dirty(cleanSector));
        events::world::GetSectorDataLayerQuery savedLayer;
        savedLayer.coord = dropSector;
        savedLayer.layerName = "fog";
        CHECK(dispatcher.query(savedLayer) == std::optional<std::vector<uint8_t>>(layer.data));
        CHECK(dispatcher.query(events::world::GetPersistedStreamingConfigQuery{}).loadRadius == 3.0f);

        // An edit after Stop reaches its sector as well.
        f.moveTo(services::internal::toHandle(scene::EntityRegistry::findByUUID(untouched)),
                 glm::vec3(-160.0f, 0.0f, -260.0f));
        CHECK(f.dirty(cleanSector));

        f.updateFrames(2);
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{movedUUID});
        CHECK(f.savedUUIDs(origin) == sorted({crossingUUID, neighbour}));
        const auto& manager = f.worldService.getSectorManager();
        CHECK(f.savedPositionX(manager.getSector(dropSector)->filePath, movedUUID) == doctest::Approx(160.0f));
        CHECK(f.savedPositionX(manager.getSector(cleanSector)->filePath, untouched) == doctest::Approx(-160.0f));
    }

    TEST_CASE("Stop keeps the streaming override of the edited world only")
    {
        PlaySceneFixture f("VertexForge_PlayOverride");
        auto& dispatcher = events::EventDispatcher::instance();
        REQUIRE(f.persistence.newScene());
        f.createWorld();
        const std::string otherWorld = f.writeOtherWorld();

        const auto tune = [&](float loadRadius)
        {
            events::world::SetStreamingConfigOverrideCommand command;
            command.config = dispatcher.query(events::world::GetPersistedStreamingConfigQuery{});
            command.config.loadRadius = loadRadius;
            dispatcher.execute(command);
        };
        const auto tuned = [&] { return dispatcher.query(events::world::GetStreamingConfigOverrideQuery{}); };
        tune(2.0f);
        f.mode.setMode(EditorMode::Play);
        REQUIRE(tuned().has_value());

        SUBCASE("the last one wins")
        {
            tune(3.0f); // tuned while playing
            f.stop();
            REQUIRE(tuned().has_value());
            CHECK(tuned()->loadRadius == 3.0f);
            CHECK(dispatcher.query(events::world::GetPersistedStreamingConfigQuery{}).loadRadius != 3.0f);
        }
        SUBCASE("cleared while playing")
        {
            dispatcher.execute(events::world::ClearStreamingConfigOverrideCommand{});
            f.stop();
            CHECK_FALSE(tuned().has_value());
        }
        SUBCASE("a world opened by a script keeps its own")
        {
            REQUIRE(f.worldService.loadWorld(otherWorld));
            CHECK_FALSE(tuned().has_value());
            tune(3.0f);
            f.stop();
            CHECK_FALSE(tuned().has_value());
        }
        CHECK(f.worldService.isWorldMode());
    }

    TEST_CASE("A world opened with Load World is still open after Stop")
    {
        PlaySceneFixture f("VertexForge_PlayLoadedWorld");
        REQUIRE(f.persistence.newScene());
        events::world::LoadWorldCommand load;
        load.filePath = f.writeOtherWorld();
        REQUIRE(events::EventDispatcher::instance().execute(load));

        f.mode.setMode(EditorMode::Play);
        f.stop();
        CHECK(f.worldService.isWorldMode());
    }

    TEST_CASE("A scene saved under another path is that file from then on")
    {
        PlaySceneFixture f("VertexForge_SaveSceneAs");
        f.open(f.saveFlatScene("Level.vfScene"));
        REQUIRE(f.saveSceneCommand("Copy.vfScene"));
        const std::string copy = (f.project / "Copy.vfScene").string();
        CHECK(f.currentScene() == copy);

        f.mode.setMode(EditorMode::Play);
        f.stop();
        CHECK(f.currentScene() == copy);

        REQUIRE(f.persistence.newScene());
        CHECK(f.currentScene().empty());
    }

    TEST_CASE("Play does not start while a scene load is still to come")
    {
        PlaySceneFixture f("VertexForge_PlayDuringLoad");
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [](const events::scripting::IsScriptsCompiledQuery&) { return true; });
        events::editor::SetEditorModeCommand play;
        play.mode = EditorMode::Play;

        REQUIRE(f.persistence.loadScene(f.saveFlatScene("Level.vfScene"))); // queued until update()
        dispatcher.execute(play);
        CHECK_FALSE(f.mode.isPlayMode());

        f.persistence.update();
        dispatcher.execute(play);
        CHECK(f.mode.isPlayMode());

        f.mode.setMode(EditorMode::Edit); // the restore is queued as well
        dispatcher.execute(play);
        CHECK_FALSE(f.mode.isPlayMode());
        f.persistence.update();
    }

    TEST_CASE("Nothing is saved in Play, nor after Stop until the edited scene is back")
    {
        PlaySceneFixture f("VertexForge_PlaySaves");
        const world::SectorCoord sector(1, 2);
        REQUIRE(f.persistence.newScene());
        f.createWorld();
        const auto entity = f.createEntity("Saved", glm::vec3(150.0f, 0.0f, 250.0f));
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        const std::string sectorFile = f.worldService.getSectorManager().getSector(sector)->filePath;
        f.moveTo(entity, glm::vec3(160.0f, 0.0f, 260.0f)); // an unsaved edit, so the sector stays loaded in Play

        const auto checkRefused = [&]
        {
            CHECK_FALSE(f.worldService.saveWorld({}));
            CHECK_FALSE(f.worldService.saveSector(0, sector, sectorFile));
            CHECK_FALSE(f.saveSceneCommand("Level.vfScene"));
            CHECK_FALSE(std::filesystem::exists(f.project / "Level.vfScene"));
            CHECK(f.savedPositionX(sectorFile, uuid) == doctest::Approx(150.0f));
        };

        f.mode.setMode(EditorMode::Play);
        f.moveTo(entity, glm::vec3(170.0f, 0.0f, 270.0f));
        checkRefused();
        CHECK_FALSE(f.worldService.createWorld("Other", (f.project / "Other.vfworld").string(),
                                               world::SectorConfig{}, world::SectorStreamingConfig{}));

        f.mode.setMode(EditorMode::Edit); // the restore waits for the next update
        checkRefused();

        f.persistence.update();
        CHECK(f.worldService.saveWorld({}));
        CHECK(f.savedPositionX(sectorFile, uuid) == doctest::Approx(160.0f));
        CHECK(f.saveSceneCommand("Level.vfScene"));
    }

    TEST_CASE("The MCP tools that follow play_stop in one drain wait for the edited scene")
    {
        PlaySceneFixture f("VertexForge_PlayDrain");
        events::EventDispatcher::instance().registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [](const events::scripting::IsScriptsCompiledQuery&) { return true; });
        test_scene_stubs::stubCommand<events::scripting::StopScriptDebuggerCommand>();
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;
        mcp::tools::registerPlayModeTools(registry, mcp::tools::ToolContext{queue});
        mcp::tools::registerSceneTools(registry, mcp::tools::ToolContext{queue});
        const auto failed = [&registry](const char* tool, const nlohmann::json& args = nlohmann::json::object())
        {
            return registry.find(tool)->handler(args).isError;
        };
        const nlohmann::json level{{"path", "Level.vfScene"}};

        REQUIRE(f.persistence.newScene());
        const uint64_t edited = f.uuidOf(f.createEntity("Edited", glm::vec3(0.0f)));
        REQUIRE_FALSE(failed("play_start"));
        const uint64_t spawned = f.uuidOf(f.createEntity("Spawned", glm::vec3(0.0f)));
        CHECK(failed("scene_save", level));
        REQUIRE_FALSE(failed("play_stop"));

        // Still the same drain: the finished game is the open scene.
        REQUIRE(f.alive(spawned));
        CHECK(failed("play_start"));
        CHECK(failed("scene_save", level));
        CHECK(failed("scene_new"));
        CHECK_FALSE(f.mode.isPlayMode());

        f.persistence.update();
        CHECK(f.alive(edited));
        CHECK_FALSE(f.alive(spawned));
        CHECK_FALSE(failed("scene_save", level));
        CHECK_FALSE(failed("play_start"));
        f.stop();
        CHECK(f.alive(edited));
    }

    TEST_CASE("VK-1904: Stop leaves the time running at 1x, whatever a script's onDestroy did to it")
    {
        PlaySceneFixture f("VertexForge_PlayStopTime");
        auto& dispatcher = events::EventDispatcher::instance();
        REQUIRE(f.persistence.newScene());
        f.mode.setMode(EditorMode::Play);

        // Stands for the scripting service, which runs every onDestroy in this notification.
        int calls = 0;
        const auto token = dispatcher.subscribe<events::editor::EditorModeChangedNotification>(
            [&calls](const events::editor::EditorModeChangedNotification&)
            {
                ++calls;
                engineTime::Timer::freeze();
                engineTime::Timer::setTimeScale(0.1);
            });
        f.stop();
        dispatcher.unsubscribe(token);

        CHECK(calls == 1);
        CHECK_FALSE(engineTime::Timer::isFrozen());
        CHECK(engineTime::Timer::getTimeScale() == 1.0);
        engineTime::Timer::resetGameTime();
    }

    TEST_CASE("VK-1904: Stop's scene restore gives the shader clock back the value it had when Play started")
    {
        using engineTime::Timer;
        PlaySceneFixture f("VertexForge_PlayShaderClock");
        const std::string other = f.saveFlatScene("Other.vfScene");
        REQUIRE(f.persistence.newScene());
        const auto tick = []
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            Timer::update();
        };
        Timer::initialize(); // nothing ticks the Timer in Tests
        Timer::resetGameTime();
        tick();
        const double edited = Timer::getShaderTime();

        f.mode.setMode(EditorMode::Play);
        CHECK(Timer::getShaderTime() == edited);
        Timer::setTimeScale(100000.0); // a script's Time::setScale has no upper limit
        tick();
        const double played = Timer::getShaderTime();
        REQUIRE(played > edited + 100.0);

        f.open(other); // clears the scene too, but the game goes on
        CHECK(Timer::getShaderTime() == played);

        f.mode.setMode(EditorMode::Edit);
        CHECK(Timer::getShaderTime() == played); // the game's scene is still the open one
        f.persistence.update();
        CHECK(Timer::getShaderTime() == edited);

        // Only that restore: another new scene in edit mode leaves the clock alone.
        tick();
        const double later = Timer::getShaderTime();
        REQUIRE(later > edited);
        REQUIRE(f.persistence.newScene());
        CHECK(Timer::getShaderTime() == later);
        Timer::resetGameTime();
    }

    TEST_CASE("The editor reports the time scale a script set, and clamps the one it sets itself")
    {
        PlaySceneFixture f("VertexForge_PlayTimeScale");
        auto& dispatcher = events::EventDispatcher::instance();
        const auto shown = [&dispatcher] { return dispatcher.query(events::editor::GetTimeScaleQuery{}); };
        REQUIRE(f.persistence.newScene());
        f.mode.setMode(EditorMode::Play);
        CHECK(shown() == 1.0f);

        engineTime::Timer::setTimeScale(0.25); // what the script's Time::setScale does
        CHECK(shown() == 0.25f);

        events::editor::SetTimeScaleCommand command;
        command.scale = 20.0f;
        dispatcher.execute(command);
        CHECK(shown() == 8.0f);
        CHECK(engineTime::Timer::getTimeScale() == 8.0);

        f.stop();
        CHECK(shown() == 1.0f);
        engineTime::Timer::resetGameTime();
    }
}
