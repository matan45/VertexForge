#include <doctest.h>

#include "test_play_scene_fixture.hpp"

#include <events/scene/SceneManagementEvents.hpp>
#include <events/scene/StreamingZoneEvents.hpp>
#include <scene/PrimaryCamera.hpp>
#include <serialization/SceneSerialization.hpp>

#include <utility>

// A scene that a game loads next to the open one ends with it, and so do the loads that still wait and the trigger zones.
// Before, a name was refused in the second Play, and a zone loaded its scene into the one that was edited after Stop.

using namespace world_test;

namespace
{
    using Names = std::vector<std::string>;

    struct AdditiveFixture : PlaySceneFixture
    {
        static constexpr glm::vec3 outside{100.0f, 0.0f, 0.0f};
        static constexpr glm::vec3 inside{0.0f}; // of every zone
        const std::string annex;                 // the file of the additive scenes
        const std::string level;                 // is open, its camera is outside

        explicit AdditiveFixture(const char* directory)
            : PlaySceneFixture(directory), annex(saveFlatScene("Annex.vfScene")), level((project / "Level.vfScene").string())
        {
            registry().clear<components::CameraComponent>(); // of other tests
            REQUIRE(persistence.newScene());
            registry().emplace<components::CameraComponent>(raw(createEntity("Eye", outside))).isPrimary = true;
            REQUIRE(persistence.saveScene(level));
            open(level);
        }

        bool request(const std::string& name) { return request(name, annex); }
        static bool request(const std::string& name, const std::string& file)
        {
            events::scene::LoadSceneAdditiveCommand command;
            command.scenePath = file;
            command.sceneName = name;
            return dispatcher().execute(command);
        }

        static bool unload(const std::string& name)
        {
            events::scene::UnloadAdditiveSceneCommand command;
            command.sceneName = name;
            return dispatcher().execute(command);
        }

        static bool setActive(const std::string& name)
        {
            events::scene::SetActiveSceneCommand command;
            command.sceneName = name;
            return dispatcher().execute(command);
        }

        static std::string activeScene() { return dispatcher().query(events::scene::GetActiveSceneQuery{}); }

        static bool isLoaded(const std::string& name, bool orWaiting = false)
        {
            events::scene::IsSceneLoadedQuery query;
            query.sceneName = name;
            query.orWaiting = orWaiting;
            return dispatcher().query(query);
        }

        static Names loaded()
        {
            Names names = dispatcher().query(events::scene::GetLoadedScenesQuery{});
            std::ranges::sort(names);
            return names;
        }

        uint32_t addZone() { return addZone(annex); }
        static uint32_t addZone(const std::string& file)
        {
            events::scene::SetStreamingTriggerZoneCommand command;
            command.boundsMin = glm::vec3(-10.0f);
            command.boundsMax = glm::vec3(10.0f);
            command.scenePath = file;
            return dispatcher().execute(command);
        }

        static bool removeZone(uint32_t id)
        {
            events::scene::RemoveStreamingTriggerZoneCommand command;
            command.zoneId = id;
            return dispatcher().execute(command);
        }

        static std::string sceneOf(uint32_t zone) { return "Annex_zone_" + std::to_string(zone); }

        static void look(const glm::vec3& from)
        {
            const entt::entity camera = scene::findGameCamera(registry());
            REQUIRE(camera != entt::null);
            registry().get<components::TransformComponent>(camera).position = from;
        }

        void frames(int count)
        {
            for (int frame = 0; frame < count; ++frame)
                persistence.update();
        }

        // What is below the scene root, sorted.
        Names roots() const
        {
            Names names;
            for (const auto& child : sceneGraph->GetRoot().getChildren())
                names.push_back(child.getName());
            std::ranges::sort(names);
            return names;
        }
    };
}

TEST_SUITE("AdditiveScenes")
{
    TEST_CASE("Stop ends the additive scenes of the game, the loads that wait and the trigger zones")
    {
        AdditiveFixture f("VertexForge_Additive_Stop");
        REQUIRE(f.request("Before")); // loaded in Edit mode: it belongs to the scene that Stop brings back
        f.frames(1);
        for (int session = 0; session < 2; ++session) // a name was taken in the second Play
        {
            CAPTURE(session);
            f.play();
            REQUIRE(f.request("Annex"));
            REQUIRE(f.request("Later"));
            const uint32_t zone = f.addZone();
            f.look(f.inside);
            f.frames(1);
            REQUIRE(f.roots() == Names{"Annex", "Before", "Eye"});
            REQUIRE(f.isLoaded(f.sceneOf(zone), true)); // waits behind Later
            REQUIRE(f.setActive("Annex"));

            f.mode.setMode(services::EditorMode::Edit);
            CHECK_FALSE(f.isLoaded("Later", true));
            f.frames(1); // the restore
            CHECK_FALSE(f.isLoaded("Annex"));
            CHECK(f.activeScene() == "Main");

            f.look(f.inside); // an edit
            f.frames(5);
            CHECK(f.roots() == Names{"Before", "Eye"});
            CHECK(f.loaded() == Names{"Before", "Main"});
            CHECK_FALSE(f.request("Before"));
            CHECK_FALSE(f.removeZone(zone));
            f.look(f.outside);
        }
        CHECK(f.unload("Before"));
        CHECK(f.roots() == Names{"Eye"});
    }

    TEST_CASE("an additive scene whose entity is gone is not loaded, and a copy of that entity is an ordinary one")
    {
        AdditiveFixture f("VertexForge_Additive_Entity");
        REQUIRE(f.request("Annex"));
        f.frames(1);
        REQUIRE(f.setActive("Annex"));
        const auto container = services::internal::toHandle(f.sceneGraph->GetRoot().getChildren().back().getHandle());
        REQUIRE(f.registry().all_of<components::AdditiveSceneComponent>(f.raw(container)));

        std::vector<services::EntityHandle> copies{f.hierarchy.duplicateEntity(container)};
        events::scene::CopyEntityToJsonQuery copy;
        copy.entity = container;
        copies.push_back(f.instantiate(f.dispatcher().query(copy)));
        for (const auto made : copies)
        {
            CHECK(f.registry().valid(f.raw(made)));
            CHECK_FALSE(f.registry().all_of<components::AdditiveSceneComponent>(f.raw(made)));
        }
        CHECK(f.loaded() == Names{"Annex", "Main"});

        REQUIRE(f.deleteEntity(container)); // by a script
        CHECK(f.loaded() == Names{"Main"});
        CHECK_FALSE(f.isLoaded("Annex"));
        CHECK(f.activeScene() == "Main");
        CHECK_FALSE(f.setActive("Annex"));
        CHECK_FALSE(f.unload("Annex"));
        CHECK(f.request("Annex"));
        f.frames(1);
        CHECK(f.isLoaded("Annex"));
        CHECK(f.activeScene() == "Main");
    }

    TEST_CASE("a scene load that is called off gives the names back")
    {
        AdditiveFixture f("VertexForge_Additive_Cancel");
        REQUIRE(f.request("Annex"));
        f.frames(1);
        REQUIRE(f.persistence.loadScene(f.level));
        CHECK(f.loaded() == Names{"Main"});
        f.dispatcher().execute(events::scene::CancelPendingSceneLoadsCommand{});
        CHECK(f.loaded() == Names{"Annex", "Main"});
        CHECK_FALSE(f.request("Annex"));
    }

    TEST_CASE("a scene load ends what belongs to the scene before it, and keeps what is asked after it")
    {
        bool newSceneFirst = false; // as Scene::load does. Scene::loadAsync only asks for the load
        int budget = 0;
        SUBCASE("a load") {}
        SUBCASE("a new scene and a load") { newSceneFirst = true; }
        SUBCASE("a load over several frames, as in the Runtime") { budget = 1; }

        AdditiveFixture f("VertexForge_Additive_Load");
        const std::string next = f.saveFlatScene("Next.vfScene");
        f.open(f.level);
        f.persistence.setIncrementalLoadBudget(budget);
        REQUIRE(f.request("Annex"));
        REQUIRE(f.request("Early"));
        const uint32_t earlyZone = f.addZone();
        f.frames(1);
        REQUIRE(f.isLoaded("Annex"));
        REQUIRE(f.setActive("Annex"));

        const LoggedErrors log;
        if (newSceneFirst)
        {
            REQUIRE(f.dispatcher().execute(events::scene::NewSceneCommand{}));
            f.frames(3);
            CHECK(f.roots().empty());
        }
        events::scene::LoadSceneCommand load;
        load.filePath = next;
        REQUIRE(f.dispatcher().execute(load));
        CHECK(f.activeScene() == "Main");
        CHECK_FALSE(f.isLoaded("Early", true));
        CHECK(f.request("Annex")); // the name is free again
        const uint32_t lateZone = f.addZone();

        f.frames(6); // that scene has no camera, which counts as the origin
        CHECK(f.roots() == Names{"Annex", f.sceneOf(lateZone), "FromFile"});
        CHECK(f.isLoaded("Annex"));
        CHECK_FALSE(f.removeZone(earlyZone));
        CHECK(f.removeZone(lateZone));
        CHECK(f.roots() == Names{"Annex", "FromFile"});
        CHECK(log.count("dditive scene", util::LogLevel::Warning) == 0);
    }

    TEST_CASE("a name is taken while its load waits")
    {
        AdditiveFixture f("VertexForge_Additive_Name");
        REQUIRE(f.request("Annex"));
        CHECK_FALSE(f.request("Annex"));
        CHECK_FALSE(f.isLoaded("Annex"));
        CHECK(f.isLoaded("Annex", true));
        CHECK_FALSE(f.isLoaded("Other", true));

        f.frames(3);
        CHECK(f.roots() == Names{"Annex", "Eye"});
        CHECK(f.isLoaded("Annex"));
        CHECK_FALSE(f.request("Annex"));

        REQUIRE(f.setActive("Annex"));
        CHECK(f.unload("Annex"));
        CHECK(f.activeScene() == "Main");
        CHECK(f.roots() == Names{"Eye"});
        CHECK_FALSE(f.isLoaded("Annex", true));
        CHECK(f.request("Annex"));
    }

    TEST_CASE("an unload says of each entity that it is deleted, and by then the scene is not loaded")
    {
        AdditiveFixture f("VertexForge_Additive_Deleted");
        REQUIRE(f.request("Annex"));
        f.frames(1);
        REQUIRE(f.setActive("Annex"));
        Names deleted;
        const events::ScopedSubscription subscription(f.dispatcher().subscribe<events::scene::EntityDeletedNotification>(
            [&](const events::scene::EntityDeletedNotification& notification)
            {
                deleted.push_back(scene::Entity(f.raw(notification.entity)).getName());
                CHECK_FALSE(notification.streamedOut);
                CHECK_FALSE(f.isLoaded("Annex"));
                CHECK(f.activeScene() == "Main");
                CHECK_FALSE(f.unload("Annex")); // from an onDestroy
            }));
        CHECK(f.unload("Annex"));
        CHECK(deleted == Names{"Annex", "FromFile"});
        CHECK(f.roots() == Names{"Eye"});
    }

    TEST_CASE("the unload of a scene that still waits takes its load back")
    {
        AdditiveFixture f("VertexForge_Additive_Waiting");
        int unloads = 0;
        const events::ScopedSubscription subscription(f.dispatcher().subscribe<events::scene::AdditiveSceneUnloadedNotification>(
            [&unloads](const events::scene::AdditiveSceneUnloadedNotification&) { ++unloads; }));
        for (const char* name : {"A", "B", "C"})
            REQUIRE(f.request(name));

        CHECK(f.unload("B"));
        CHECK_FALSE(f.unload("B"));
        f.frames(5);
        CHECK(f.roots() == Names{"A", "C", "Eye"});
        CHECK(unloads == 0); // nobody heard that it was loaded
    }

    TEST_CASE("a trigger zone that the camera leaves lets go of its scene, also of one that never came")
    {
        AdditiveFixture f("VertexForge_Additive_Zone");
        const LoggedErrors log;
        std::string file = f.annex;
        Names others;
        SUBCASE("it is loaded") {}
        SUBCASE("its load still waits") { others = {"A", "B", "C"}; }
        SUBCASE("its file is missing") { file = (f.project / "Missing.vfScene").string(); }

        for (const auto& name : others)
            REQUIRE(f.request(name));
        const uint32_t zone = f.addZone(file);
        for (int visit = 1; visit <= 2; ++visit)
        {
            CAPTURE(visit);
            f.look(f.inside);
            f.frames(others.empty() ? 2 : 1);
            CHECK(f.isLoaded(f.sceneOf(zone)) == (file == f.annex && others.empty()));

            f.look(f.outside);
            f.frames(6);
            Names expected = others;
            expected.push_back("Eye");
            CHECK(f.roots() == expected);
            if (file != f.annex) // once per visit, not in every frame
            {
                CHECK(log.count("Failed to load additive scene") == visit);
                CHECK(log.count("is not loaded", util::LogLevel::Warning) == visit);
            }
            for (const auto& name : others) // loaded by now
                REQUIRE(f.unload(name));
            for (const auto& name : others)
                REQUIRE(f.request(name));
        }
    }

    TEST_CASE("a save slot brings its additive scenes back under their names")
    {
        AdditiveFixture f("VertexForge_Additive_Slot");
        const std::string slot = (f.project / "Slot.vfScene").string();
        const uint32_t zone = f.addZone();
        REQUIRE(f.request("Extra"));
        f.look(f.inside);
        f.frames(4);
        const Names all{f.sceneOf(zone), "Extra", "Eye"};
        REQUIRE(f.roots() == all);
        REQUIRE(serialization::SceneSerialization::saveScene(*f.sceneGraph, slot)); // as SaveService does

        REQUIRE(f.persistence.loadScene(slot));
        REQUIRE(f.request("Extra")); // before anybody can know what the slot holds
        f.frames(3);
        CHECK(f.roots() == all);
        CHECK(f.isLoaded("Extra"));
        CHECK(f.isLoaded(f.sceneOf(zone)));
        CHECK_FALSE(f.request("Extra"));

        // The script of the slot makes its zone again, and that one answers for the scene that is there.
        const uint32_t again = f.addZone();
        const uint32_t second = f.addZone();
        f.frames(5);
        CHECK_FALSE(f.isLoaded(f.sceneOf(again)));
        CHECK(f.isLoaded(f.sceneOf(second)));
        CHECK(f.roots().size() == 4);
        f.look(f.outside);
        f.frames(2);
        CHECK(f.roots() == Names{"Extra", "Eye"});
        CHECK(f.unload("Extra"));
        CHECK(f.roots() == Names{"Eye"});
    }

    TEST_CASE("a trigger zone whose name is taken loads its scene under another one")
    {
        AdditiveFixture f("VertexForge_Additive_Taken");
        const std::string other = f.saveFlatScene("Other.vfScene");
        f.open(f.level);
        const uint32_t zone = f.addZone();
        REQUIRE(f.request(f.sceneOf(zone), other)); // as from a slot of another session, where zones had other numbers
        f.look(f.inside);
        f.frames(4);
        CHECK(f.roots() == Names{f.sceneOf(zone), f.sceneOf(zone + 1), "Eye"});
        f.look(f.outside);
        f.frames(2);
        CHECK(f.roots() == Names{f.sceneOf(zone), "Eye"});
    }

    TEST_CASE("a script may change the trigger zones while one of them lets go of its scene")
    {
        AdditiveFixture f("VertexForge_Additive_Callback");
        const std::vector<uint32_t> zones{f.addZone(), f.addZone(), f.addZone()};
        f.look(f.inside);
        f.frames(5);
        REQUIRE(f.roots().size() == 4);

        Names unloaded;
        const events::ScopedSubscription subscription(f.dispatcher().subscribe<events::scene::AdditiveSceneUnloadedNotification>(
            [&](const events::scene::AdditiveSceneUnloadedNotification& notification)
            {
                unloaded.push_back(notification.sceneName);
                if (unloaded.size() > 1)
                    return;
                for (const uint32_t zone : zones)
                    f.removeZone(zone);
                for (int i = 0; i < 100; ++i) // the table grows
                    f.addZone();
            }));
        SUBCASE("the camera leaves") { f.look(f.outside); }
        SUBCASE("a zone is removed")
        {
            f.look(f.outside);
            CHECK(f.removeZone(zones.front()));
        }
        f.frames(3);

        CHECK(f.roots() == Names{"Eye"});
        std::ranges::sort(unloaded);
        Names all;
        for (const uint32_t zone : zones)
        {
            all.push_back(f.sceneOf(zone));
            CHECK_FALSE(f.removeZone(zone));
        }
        std::ranges::sort(all);
        CHECK(unloaded == all); // each of them once
    }

    TEST_CASE("a script may remove the trigger zone that it hears of, or change the scene then")
    {
        AdditiveFixture f("VertexForge_Additive_Heard");
        for (int i = 0; i < 20; ++i)
            f.addZone();
        int heard = 0;
        bool leave = false;
        const events::ScopedSubscription onEnter(f.dispatcher().subscribe<events::scene::StreamingZoneActivatedNotification>(
            [&](const events::scene::StreamingZoneActivatedNotification& notification)
            {
                if (!leave)
                    heard += f.removeZone(notification.zoneId);
            }));
        const events::ScopedSubscription onLeave(f.dispatcher().subscribe<events::scene::AdditiveSceneUnloadedNotification>(
            [&](const events::scene::AdditiveSceneUnloadedNotification&)
            {
                ++heard;
                CHECK(f.persistence.loadScene(f.level)); // forgets every zone
            }));
        SUBCASE("removed when it takes effect")
        {
            f.look(f.inside);
            f.frames(3);
            CHECK(heard == 20);
        }
        SUBCASE("another scene when the first one lets go")
        {
            leave = true;
            f.look(f.inside);
            f.frames(25);
            REQUIRE(f.roots().size() == 21);
            f.look(f.outside);
            f.frames(3);
            CHECK(heard == 1);
        }
        CHECK(f.roots() == Names{"Eye"});
        CHECK(f.loaded() == Names{"Main"});
    }
}
