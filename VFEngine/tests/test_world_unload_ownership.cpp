#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include "scene/HierarchyMatrix.hpp"

#include <algorithm>
#include <optional>
#include <string>

// VK-1950: a sector does not unload while the scene file has the only good copy of one of its entities. After the next save it
// does. A delete and its undo count while the sector still loads or unloads (8 entities a frame).

using namespace world_test;
using world::SectorState;

namespace
{
    struct BusyFixture : OwnershipFixture
    {
        Uuids crowd;     // in the sector `home`
        uint64_t pebble; // in the sector `origin`

        explicit BusyFixture(const char* directory) : OwnershipFixture(directory)
        {
            createWorld();
            for (int i = 0; i < 40; ++i)
                crowd.push_back(uuidOf(createEntity("Crowd", homePosition)));
            pebble = uuidOf(createEntity("Pebble", originPosition));
            REQUIRE(save());
        }

        bool settle() { return updateUntil([] { return fileStatus().waitingEntities == 0 && !isLoading(); }); }

        void unload(const world::SectorCoord& coord)
        {
            REQUIRE(worldService.unloadSector(0, coord));
            REQUIRE(updateUntil([] { return streaming().pendingEntityUnloads == 0; }));
        }

        // The sector starts to unload, and some of its entities are still there.
        uint64_t startUnload(const world::SectorCoord& coord)
        {
            REQUIRE(worldService.unloadSector(0, coord));
            updateFrames(1);
            REQUIRE(alive(crowd.back()));
            return crowd.back();
        }

        static std::string textOf(uint64_t uuid)
        {
            events::scene::CopyEntityToJsonQuery copy;
            copy.entity = services::internal::toHandle(scene::EntityRegistry::findByUUID(uuid));
            return dispatcher().query(copy);
        }

        static void undoDelete(const std::string& text, std::optional<services::EntityHandle> parent = std::nullopt)
        {
            events::scene::InstantiateEntityFromJsonCommand command;
            command.jsonText = text;
            command.parent = parent;
            command.restoresDeleted = true;
            REQUIRE(dispatcher().execute(command).has_value());
        }

        static std::ptrdiff_t copiesOf(uint64_t uuid)
        {
            std::ptrdiff_t copies = 0;
            for (const auto entity : registry().view<components::UUIDComponent>())
                copies += registry().get<components::UUIDComponent>(entity).id.getValue() == uuid;
            return copies;
        }

        // A saved child of an entity of the crowd.
        uint64_t createChild(uint64_t parent)
        {
            const uint64_t child = uuidOf(createEntity("Child", glm::vec3(1.0f, 2.0f, 3.0f), live(parent)));
            REQUIRE(save());
            return child;
        }

        services::EntityHandle sceneRoot() const
        {
            return services::internal::toHandle(sceneGraph->GetRoot().getHandle());
        }

        bool unloadEnds() { return updateUntil([] { return streaming().pendingEntityUnloads == 0; }); }

        // In the next session, with every sector loaded.
        std::ptrdiff_t copiesAfterRestart(uint64_t uuid)
        {
            reopen();
            for (const auto& coord : worldService.getSectorManager().getAllSectorCoords())
                worldService.loadSector(0, coord);
            REQUIRE(settle());
            return copiesOf(uuid);
        }

        // Rock is in the sector `origin`, and only the scene file has a valid copy of it.
        uint64_t rockOfTheSceneFile()
        {
            const auto rock = createEntity("Rock", originPosition);
            const uint64_t uuid = uuidOf(rock);
            REQUIRE(save());
            setSpatiallyLoaded(rock, false);
            updateFrames(1);
            unload(origin);
            REQUIRE(save());
            REQUIRE(savedRoots() == Uuids{uuid});
            REQUIRE(staleCopiesInWorldFile() == 1);
            setSpatiallyLoaded(rock, true);
            REQUIRE(updateUntil([&] { return assigned(uuid); }));
            return uuid;
        }
    };
}

TEST_SUITE("WorldUnloadOwnership")
{
    TEST_CASE("VK-1950: a delete while its sector unloads can be undone")
    {
        BusyFixture f("VertexForge_VK1950_UndoInUnload");
        const uint64_t last = f.startUnload(home);
        int way = -1;
        for (int i = 0; i < 8; ++i)
            SUBCASE(std::to_string(i).c_str()) { way = i; }
        REQUIRE(way >= 0);
        const bool loadsFirst = way % 2 == 1;       // the sector loads again before the delete
        const bool undoneLater = (way / 2) % 2 == 1; // when the sector is quiet
        const bool savedBetween = way / 4 == 1;
        CAPTURE(loadsFirst);
        CAPTURE(undoneLater);
        CAPTURE(savedBetween);

        if (loadsFirst)
            REQUIRE(f.worldService.loadSector(0, home));
        const std::string text = f.textOf(last);
        REQUIRE(f.deleteEntity(f.live(last)));
        if (undoneLater)
            REQUIRE(f.settle());
        f.undoDelete(text);
        if (savedBetween)
            REQUIRE(f.save());
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.settle());
        CHECK(f.copiesOf(last) == 1);
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(last) == 1);
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1950: a delete while its sector fills is saved")
    {
        BusyFixture f("VertexForge_VK1950_DeleteInLoad");
        uint64_t gone = 0;
        bool played = false;
        bool restartedAtOnce = false;
        SUBCASE("one that has just come")
        {
            f.open(f.scenePath());
            REQUIRE(f.updateUntil([&] { return f.alive(f.crowd.front()); }));
            gone = f.crowd.front();
        }
        SUBCASE("one that has just come, and the next session starts before the sector is full")
        {
            f.open(f.scenePath());
            REQUIRE(f.updateUntil([&] { return f.alive(f.crowd.front()); }));
            gone = f.crowd.front();
            restartedAtOnce = true;
        }
        SUBCASE("one that has just come, then Play and Stop")
        {
            f.open(f.scenePath());
            REQUIRE(f.updateUntil([&] { return f.alive(f.crowd.front()); }));
            gone = f.crowd.front();
            played = true;
        }
        SUBCASE("one that was there before its turn")
        {
            f.writeOldScene();
            f.open(f.scenePath());
            REQUIRE(f.worldService.loadSector(0, home));
            REQUIRE(f.updateUntil([&] { return f.streaming().pendingEntitySpawns > 0; }));
            gone = f.crowd.back();
        }
        REQUIRE(f.stateOf(home) == SectorState::Loading);
        REQUIRE(f.deleteEntity(f.live(gone)));
        if (played)
        {
            f.play();
            f.updateFrames(2);
            f.stop();
        }
        if (!restartedAtOnce)
        {
            REQUIRE(f.loadAndWait(home));
            REQUIRE(f.settle());
            CHECK(f.copiesOf(gone) == 0);
        }
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(gone) == 0);
        CHECK(f.liveRoots().size() == 40);
    }

    TEST_CASE("VK-1950: an unload does not take an entity that only the scene file has")
    {
        BusyFixture f("VertexForge_VK1950_OnlySceneFile");
        uint64_t rock = 0;
        SUBCASE("it was pinned while its sector was away") { rock = f.rockOfTheSceneFile(); }
        SUBCASE("it was moved into an unloaded sector, and this is the next session")
        {
            f.unload(origin);
            rock = f.crowd.front();
            f.moveTo(f.live(rock), originPosition);
            REQUIRE(f.save()); // before the sector has loaded
            REQUIRE(f.savedRoots() == Uuids{rock});
            f.reopen();
            REQUIRE(f.isLoaded(origin));
        }
        SUBCASE("its sector file could not be written")
        {
            rock = f.uuidOf(f.createEntity("Rock", originPosition));
            f.updateFrames(1);
            const LockedFile locked(f.sectorFile(origin));
            CHECK_FALSE(f.save());
        }
        const std::size_t before = f.liveRoots().size();
        CHECK_FALSE(f.unloadCheck(origin).refusal.empty());
        CHECK_FALSE(f.worldService.unloadSector(0, origin));
        CHECK(f.stateOf(origin) == SectorState::Loaded);

        // Nor does the camera take it.
        we::SetStreamingConfigOverrideCommand streams;
        streams.config = f.dispatcher().query(we::GetPersistedStreamingConfigQuery{});
        streams.config.editModeStreaming = true;
        f.dispatcher().execute(streams);
        f.lookFrom(glm::vec3(50000.0f, 0.0f, 0.0f));
        f.updateFrames(20);
        CHECK(f.stateOf(home) == SectorState::Unloaded);
        CHECK(f.stateOf(origin) == SectorState::Loaded);
        CHECK(f.copiesOf(rock) == 1);
        f.dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});

        REQUIRE(f.save()); // writes it into the sector's file
        f.unload(origin);
        CHECK_FALSE(f.alive(rock));
        CHECK(f.copiesAfterRestart(rock) == 1);
        CHECK(f.liveRoots().size() == before);
    }

    TEST_CASE("VK-1950: an entity that is put under one that goes does not go with it")
    {
        BusyFixture f("VertexForge_VK1950_UnderOneThatGoes");
        const uint64_t parent = f.startUnload(home);
        REQUIRE(f.reparent(f.live(f.pebble), f.live(parent)));
        f.moveTo(f.live(f.pebble), glm::vec3(1.0f, 0.0f, 0.0f)); // beside its parent
        bool joins = false;
        bool loadAgain = false;
        SUBCASE("it stands on the ground that goes, until the next session") {}
        SUBCASE("it stands on the ground that goes, until that is loaded again") { loadAgain = true; }
        SUBCASE("it stands in its own sector")
        {
            joins = true;
            f.moveTo(f.live(f.pebble), originPosition - homePosition);
        }
        SUBCASE("the scene is saved at once") { REQUIRE(f.save()); }
        SUBCASE("Play and Stop come in between")
        {
            f.play();
            CHECK(f.copiesOf(f.pebble) == 1); // the game has it
            CHECK_FALSE(f.alive(parent));
            f.updateFrames(2);
            f.stop();
        }
        CAPTURE(joins);
        CAPTURE(loadAgain);
        REQUIRE(f.updateUntil([&] { return f.streaming().pendingEntityUnloads == 0; }));
        f.updateFrames(1);
        CHECK(f.copiesOf(f.pebble) == 1);
        CHECK_FALSE(f.alive(parent));
        CHECK(f.assigned(f.pebble) == joins);
        f.updateFrames(30);
        CHECK(f.stateOf(home) == SectorState::Unloaded); // the one that stayed does not load it again
        CHECK(f.liveRoots() == Uuids{f.pebble});
        REQUIRE(f.save());
        CHECK(f.savedRoots() == (joins ? Uuids{} : Uuids{f.pebble}));

        if (loadAgain)
        {
            REQUIRE(f.loadAndWait(home));
            REQUIRE(f.settle());
            CHECK(f.assigned(f.pebble));
            REQUIRE(f.save());
            CHECK(f.savedRoots().empty());
        }
        CHECK(f.copiesAfterRestart(f.pebble) == 1);
        CHECK(f.copiesOf(parent) == 1);
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1950: what is left behind stays where it was drawn, with its own children")
    {
        BusyFixture f("VertexForge_VK1950_LeftBehind");
        const uint64_t last = f.crowd.back();
        const uint64_t inner = f.uuidOf(f.createEntity("Inner", glm::vec3(1.0f, 2.0f, 3.0f), f.live(last)));
        const uint64_t lid = f.uuidOf(f.createEntity("Lid", glm::vec3(0.0f, 1.0f, 0.0f), f.live(f.pebble)));
        auto& parentTransform = f.registry().get<components::TransformComponent>(f.raw(f.live(last)));
        parentTransform.rotation = glm::vec3(10.0f, 120.0f, -20.0f);
        parentTransform.scale = glm::vec3(2.0f);
        f.registry().get<components::TransformComponent>(f.raw(f.live(f.pebble))).rotation = glm::vec3(0.0f, 30.0f, 5.0f);
        REQUIRE(f.save());

        REQUIRE(f.startUnload(home) == last);
        REQUIRE(f.reparent(f.live(f.pebble), f.live(inner)));
        const uint64_t added = f.uuidOf(f.createEntity("Added", glm::vec3(4.0f), f.live(last)));
        const auto drawn = [&](uint64_t uuid)
        {
            return scene::composeWorldMatrix(f.registry(), f.raw(f.live(uuid)));
        };
        const glm::mat4 before = drawn(f.pebble);
        const glm::mat4 lidBefore = drawn(lid);
        REQUIRE(f.updateUntil([&] { return f.streaming().pendingEntityUnloads == 0; }));

        CHECK(f.liveRoots() == sorted({f.pebble, added}));
        CHECK_FALSE(f.alive(inner));
        REQUIRE(f.alive(lid));
        for (int column = 0; column < 4; ++column)
        {
            CAPTURE(column);
            CHECK(glm::distance(drawn(f.pebble)[column], before[column]) < 0.01f);
            CHECK(glm::distance(drawn(lid)[column], lidBefore[column]) < 0.01f);
        }
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(f.pebble) == 1);
        CHECK(f.copiesOf(lid) == 1);
        CHECK(f.copiesOf(added) == 1);
        CHECK(f.copiesOf(inner) == 1);
        CHECK(f.liveRoots().size() == 42);
    }

    TEST_CASE("VK-1950: an undone delete in a sector that unloads is not lost with the next unload")
    {
        BusyFixture f("VertexForge_VK1950_UndoneThenUnloaded");
        const uint64_t uuid = f.startUnload(home);
        const std::string text = f.textOf(uuid);
        REQUIRE(f.deleteEntity(f.live(uuid))); // the sector's file keeps a copy, which counts as deleted now
        f.undoDelete(text);
        REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
        CHECK_FALSE(f.unloadCheck(home).refusal.empty());
        CHECK_FALSE(f.worldService.unloadSector(0, home));
        REQUIRE(f.save());
        f.unload(home);
        CHECK_FALSE(f.alive(uuid));
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(uuid) == 1);
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1950: a delete that is undone under one that goes does not lose the entity")
    {
        BusyFixture f("VertexForge_VK1950_UndoUnderOneThatGoes");
        const uint64_t child = f.createChild(f.crowd.back());
        const uint64_t parent = f.startUnload(home);
        uint64_t undone = child;
        bool played = false;
        SUBCASE("its child") {}
        SUBCASE("its child, then Play and Stop") { played = true; }
        SUBCASE("another one that goes, which is put under it") { undone = f.crowd[38]; }
        const std::string text = f.textOf(undone);
        REQUIRE(f.deleteEntity(f.live(undone)));
        f.undoDelete(text, f.live(parent));
        if (played)
        {
            f.play();
            f.updateFrames(2);
            f.stop();
        }
        REQUIRE(f.unloadEnds());
        f.updateFrames(1);
        CHECK_FALSE(f.alive(parent));
        CHECK(f.copiesOf(undone) == 1); // the delete made its copy in the file an old one
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(undone) == 1);
        CHECK(f.copiesOf(parent) == 1);
    }

    TEST_CASE("VK-1950: what is taken out of one that goes does not come twice")
    {
        BusyFixture f("VertexForge_VK1950_TakenOut");
        const uint64_t child = f.createChild(f.crowd.back());
        const uint64_t innerChild = f.createChild(f.crowd[38]);
        const uint64_t parent = f.startUnload(home);
        uint64_t group = 0;
        bool played = false;
        bool stays = true;
        const auto newGroup = [&] { group = f.uuidOf(f.createEntity("Group", glm::vec3(5.0f), f.live(parent))); };
        SUBCASE("to the scene root") { REQUIRE(f.reparent(f.live(child), f.sceneRoot())); }
        SUBCASE("under an entity of another sector") { REQUIRE(f.reparent(f.live(child), f.live(f.pebble))); }
        SUBCASE("to the scene root and back")
        {
            REQUIRE(f.reparent(f.live(child), f.sceneRoot()));
            REQUIRE(f.reparent(f.live(child), f.live(parent)));
        }
        SUBCASE("into a new group under it, and back")
        {
            newGroup();
            REQUIRE(f.reparent(f.live(child), f.live(group)));
            REQUIRE(f.reparent(f.live(child), f.live(parent)));
        }
        SUBCASE("into a new group under it")
        {
            newGroup();
            REQUIRE(f.reparent(f.live(child), f.live(group)));
        }
        SUBCASE("into a new group under it, then Play and Stop")
        {
            newGroup();
            REQUIRE(f.reparent(f.live(child), f.live(group)));
            played = true;
        }
        SUBCASE("another one that goes, into a new group: it still goes")
        {
            newGroup();
            REQUIRE(f.reparent(f.live(f.crowd[38]), f.live(group)));
            stays = false;
        }
        SUBCASE("to another one that goes: it goes with that one")
        {
            REQUIRE(f.reparent(f.live(child), f.live(f.crowd[38])));
            stays = false;
        }
        if (played)
        {
            f.play();
            f.updateFrames(2);
            f.stop();
        }
        REQUIRE(f.unloadEnds());
        f.updateFrames(1);
        CHECK(f.alive(child) == stays);
        CHECK_FALSE(f.alive(innerChild));
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.settle());
        const auto onlyOnce = [&]
        {
            for (const uint64_t uuid : {child, innerChild, parent, f.crowd[38], f.pebble})
                CHECK(f.copiesOf(uuid) == 1);
            if (group != 0)
                CHECK(f.copiesOf(group) == 1);
        };
        onlyOnce();
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(child) == 1);
        onlyOnce();
    }

    TEST_CASE("VK-1950: one that goes leaves behind what came under it, also from below another entity")
    {
        BusyFixture f("VertexForge_VK1950_GoesFromBelow");
        f.startUnload(home);
        const uint64_t leaving = f.crowd[38];
        const uint64_t group = f.uuidOf(f.createEntity("Group", originPosition));
        REQUIRE(f.reparent(f.live(f.pebble), f.live(leaving)));
        REQUIRE(f.reparent(f.live(leaving), f.live(group)));
        REQUIRE(f.unloadEnds());
        f.updateFrames(1);
        CHECK_FALSE(f.alive(leaving));
        CHECK(f.copiesOf(f.pebble) == 1);
        CHECK(f.copiesOf(group) == 1);
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(f.pebble) == 1);
        CHECK(f.copiesOf(leaving) == 1);
        CHECK(f.copiesOf(group) == 1);
    }

    TEST_CASE("VK-1950: one that went and came back can be left behind as well")
    {
        BusyFixture f("VertexForge_VK1950_CameBack");
        f.unload(origin);
        REQUIRE(f.loadAndWait(origin));
        REQUIRE(f.settle());
        const uint64_t parent = f.startUnload(home);
        REQUIRE(f.reparent(f.live(f.pebble), f.live(parent)));
        REQUIRE(f.unloadEnds());
        CHECK_FALSE(f.alive(parent));
        CHECK(f.copiesOf(f.pebble) == 1);
    }

    TEST_CASE("VK-1950: what is left behind on a socket keeps its offset from the socket")
    {
        BusyFixture f("VertexForge_VK1950_LeftOnSocket");
        const uint64_t parent = f.startUnload(home);
        REQUIRE(f.reparent(f.live(f.pebble), f.live(parent)));
        const entt::entity pebble = f.raw(f.live(f.pebble));
        f.registry().get<components::TransformComponent>(f.raw(f.live(parent))).rotation = glm::vec3(0.0f, 90.0f, 0.0f);
        auto& transform = f.registry().get<components::TransformComponent>(pebble);
        transform.position = glm::vec3(1.0f, 2.0f, 3.0f);
        transform.rotation = glm::vec3(0.0f, 30.0f, 0.0f);
        transform.scale = glm::vec3(0.5f);
        auto& socket = f.registry().emplace<components::SocketAttachmentComponent>(pebble);
        socket.parentEntity = f.raw(f.live(parent));
        socket.cachedSocketIndex = 0;
        bool onSocket = true;
        SUBCASE("it is on the socket") {}
        SUBCASE("the attachment is off")
        {
            socket.isActive = false;
            onSocket = false;
        }
        const glm::mat4 before = scene::composeWorldMatrix(f.registry(), pebble);
        REQUIRE(f.unloadEnds());
        REQUIRE(f.registry().valid(pebble));
        const auto& now = f.registry().get<components::TransformComponent>(pebble);
        CHECK(glm::distance(now.position, glm::vec3(before[3])) < 0.01f);
        CHECK((now.rotation == glm::vec3(0.0f, 30.0f, 0.0f)) == onSocket);
        CHECK(glm::distance(now.scale, glm::vec3(0.5f)) < 0.001f);
    }

    TEST_CASE("VK-1950: a child that has another parent by now does not come again with the old one")
    {
        BusyFixture f("VertexForge_VK1950_OtherParent");
        const uint64_t parent = f.uuidOf(f.createEntity("Parent", homePosition));
        const uint64_t sibling = f.uuidOf(f.createEntity("Sibling", glm::vec3(1.0f), f.live(parent)));
        const uint64_t child = f.uuidOf(f.createEntity("Child", glm::vec3(1.0f), f.live(parent)));
        const uint64_t inner = f.uuidOf(f.createEntity("Inner", glm::vec3(1.0f), f.live(child)));
        const uint64_t pinned = f.uuidOf(f.createEntity("Pinned", homePosition));
        f.setSpatiallyLoaded(f.live(pinned), false);
        f.updateFrames(3);
        REQUIRE(f.save());
        const auto everyoneOnce = [&]
        {
            for (const uint64_t uuid : {parent, sibling, child, inner, pinned, f.pebble})
                CHECK(f.copiesOf(uuid) == 1);
        };
        const auto parentOf = [&](uint64_t uuid)
        {
            return f.uuidOf(services::internal::toHandle(
                f.registry().get<components::ParentComponent>(f.raw(f.live(uuid))).parent));
        };

        uint64_t newParent = pinned;
        bool savedWhileAway = false;
        bool playedWhileAway = false;
        SUBCASE("its old sector goes and comes back") {}
        SUBCASE("a save before its old sector is back") { savedWhileAway = true; }
        SUBCASE("a save before its old sector is back, and Play") { savedWhileAway = playedWhileAway = true; }
        SUBCASE("one of another sector, which needs a save first") { newParent = f.pebble; }
        REQUIRE(f.reparent(f.live(child), f.live(newParent)));
        if (newParent == f.pebble)
        {
            CHECK_FALSE(f.worldService.unloadSector(0, home));
            REQUIRE(f.save());
        }
        f.unload(home);
        CHECK_FALSE(f.alive(parent));
        CHECK(f.copiesOf(child) == 1);
        if (savedWhileAway)
        {
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 2); // the child and its own child
            CHECK(f.copiesAfterRestart(child) == 1);
            everyoneOnce();
            CHECK(parentOf(child) == newParent);
        }
        if (playedWhileAway)
        {
            f.unload(home);
            f.lookFrom(homePosition);
            f.play();
            REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Loaded && f.alive(parent); }));
            CHECK(f.copiesOf(child) == 1);
            f.stop();
            REQUIRE(f.settle());
        }
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.settle());
        everyoneOnce();
        CHECK(parentOf(child) == newParent);
        CHECK(parentOf(inner) == child);
        CHECK(parentOf(sibling) == parent);

        REQUIRE(f.save());
        CHECK(f.staleCopiesInWorldFile() == 0);
        CHECK(f.copiesAfterRestart(child) == 1);
        everyoneOnce();
        CHECK(parentOf(child) == newParent);
    }

    TEST_CASE("VK-1950: a child is in the scene file under its new parent, and its sector's file could not be written")
    {
        BusyFixture f("VertexForge_VK1950_OldFileFirst");
        const uint64_t parent = f.uuidOf(f.createEntity("Parent", homePosition));
        const uint64_t child = f.uuidOf(f.createEntity("Child", glm::vec3(1.0f), f.live(parent)));
        REQUIRE(f.save());
        bool deleted = false;
        SUBCASE("the old parent stays") {}
        SUBCASE("the old parent is deleted") { deleted = true; }
        const uint64_t last = f.crowd.back();
        REQUIRE(f.reparent(f.live(child), f.live(last)));
        if (deleted)
            REQUIRE(f.deleteEntity(f.live(parent)));
        {
            const LockedFile locked(f.sectorFile(home));
            CHECK_FALSE(f.save());
        }
        CHECK(f.copiesAfterRestart(child) == 1);
        CHECK(f.copiesOf(last) == 1);
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(child) == 1);
        CHECK(f.copiesOf(last) == 1);
    }

    TEST_CASE("VK-1950: what the file has below a child that lives elsewhere is not lost with the child's old copy")
    {
        BusyFixture f("VertexForge_VK1950_BelowOneElsewhere");
        const uint64_t parent = f.uuidOf(f.createEntity("Parent", homePosition));
        const auto child = f.createEntity("Child", glm::vec3(1.0f, 2.0f, 3.0f), f.live(parent));
        const uint64_t childUuid = f.uuidOf(child);
        auto& childTransform = f.registry().get<components::TransformComponent>(f.raw(child));
        childTransform.rotation = glm::vec3(20.0f, 70.0f, -10.0f);
        childTransform.scale = glm::vec3(2.0f);
        const uint64_t inner = f.uuidOf(f.createEntity("Inner", glm::vec3(4.0f, 5.0f, 6.0f), child));
        f.setSpatiallyLoaded(f.live(f.pebble), false);
        f.updateFrames(3);
        REQUIRE(f.save());
        const glm::mat4 drawn = scene::composeWorldMatrix(f.registry(), f.raw(f.live(inner)));

        bool saved = false;
        bool played = false;
        SUBCASE("its sector comes back at once") {}
        SUBCASE("after a save") { saved = true; }
        SUBCASE("after a save, in Play") { saved = played = true; }
        // Two edits, and only the second one is kept: the unload gives the first one up.
        REQUIRE(f.reparent(f.live(inner), f.live(f.crowd.front())));
        REQUIRE(f.reparent(f.live(childUuid), f.live(f.pebble)));
        f.unload(home);
        CHECK_FALSE(f.alive(inner));
        if (saved)
            REQUIRE(f.save());
        if (played)
        {
            f.lookFrom(homePosition);
            f.play();
            REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Loaded && f.alive(parent); }));
            CHECK(f.copiesOf(inner) == 1);
            CHECK(f.copiesOf(childUuid) == 1);
            f.stop();
            REQUIRE(f.settle());
        }
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.settle());
        REQUIRE(f.copiesOf(inner) == 1);
        CHECK(f.copiesOf(childUuid) == 1);
        const entt::entity innerEntity = f.raw(f.live(inner));
        CHECK(f.registry().get<components::ParentComponent>(innerEntity).parent == f.raw(f.live(parent)));
        const glm::mat4 now = scene::composeWorldMatrix(f.registry(), innerEntity);
        for (int column = 0; column < 4; ++column)
        {
            CAPTURE(column);
            CHECK(glm::distance(now[column], drawn[column]) < 0.01f);
        }
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(inner) == 1);
        CHECK(f.copiesOf(childUuid) == 1);
    }

    TEST_CASE("VK-1950: a file that has a child twice loses neither")
    {
        // Worlds from before this fix can have that.
        BusyFixture f("VertexForge_VK1950_TwiceInTheFile");
        const uint64_t child = f.createChild(f.crowd.front());
        const auto second = f.createEntity("Child", glm::vec3(2.0f), f.live(f.crowd.back()));
        f.registry().replace<components::UUIDComponent>(f.raw(second), child);
        REQUIRE(f.save());
        f.unload(home);
        CHECK(f.copiesOf(child) == 0);
        REQUIRE(f.loadAndWait(home));
        CHECK(f.copiesOf(child) == 2);
        CHECK(f.copiesAfterRestart(child) == 2);
    }

    TEST_CASE("VK-1950: a child that waits for the sector of its old parent is not in the game twice")
    {
        BusyFixture f("VertexForge_VK1950_WaitsForOldSector");
        const uint64_t parent = f.uuidOf(f.createEntity("Parent", homePosition));
        const uint64_t child = f.uuidOf(f.createEntity("Child", glm::vec3(1.0f), f.live(parent)));
        f.setSpatiallyLoaded(f.live(f.pebble), false);
        f.updateFrames(3);
        REQUIRE(f.save());
        REQUIRE(f.reparent(f.live(child), f.live(f.pebble)));
        f.unload(home);
        REQUIRE(f.reparent(f.live(child), f.sceneRoot()));
        f.moveTo(f.live(child), homePosition);
        REQUIRE(f.save()); // before its sector is loaded
        CHECK(f.savedRoots() == sorted({child, f.pebble}));
        CHECK(f.staleCopiesInWorldFile() == 1);
        f.open(f.scenePath());
        f.lookFrom(homePosition);
        f.play();
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Loaded && f.alive(parent); }));
        CHECK(f.copiesOf(child) == 1);
        f.stop();
        REQUIRE(f.settle());
        CHECK(f.copiesOf(child) == 1);
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(child) == 1);
        CHECK(f.copiesOf(parent) == 1);
    }

    TEST_CASE("VK-1950: a sector that is unloaded and loaded at once gets its children back")
    {
        BusyFixture f("VertexForge_VK1950_AtOnceWithChildren");
        Uuids children;
        for (const uint64_t parent : f.crowd)
            children.push_back(f.uuidOf(f.createEntity("Child", glm::vec3(1.0f), f.live(parent))));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, home));
        int framesBetween = 0;
        SUBCASE("in the same frame") {}
        SUBCASE("while some are still there") { framesBetween = 2; }
        f.updateFrames(framesBetween);
        REQUIRE(f.alive(children.back()));
        REQUIRE(f.worldService.loadSector(0, home));
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.settle());
        for (std::size_t i = 0; i < children.size(); ++i)
        {
            CAPTURE(i);
            REQUIRE(f.copiesOf(children[i]) == 1);
            CHECK(f.registry().get<components::ParentComponent>(f.raw(f.live(children[i]))).parent ==
                  f.raw(f.live(f.crowd[i])));
        }
        CHECK(f.liveRoots().size() == 41);
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
    }

    TEST_CASE("VK-1950: the camera leaves a sector loaded until a save has its entities in its file")
    {
        BusyFixture f("VertexForge_VK1950_CameraWaits");
        uint64_t rock = 0;
        SUBCASE("it was pinned while its sector was away") { rock = f.rockOfTheSceneFile(); }
        SUBCASE("it was moved into an unloaded sector, and this is the next session")
        {
            f.unload(origin);
            rock = f.crowd.front();
            f.moveTo(f.live(rock), originPosition);
            REQUIRE(f.save()); // before the sector has loaded
            f.reopen();
        }
        REQUIRE(f.assigned(rock));
        we::SetStreamingConfigOverrideCommand streams;
        streams.config = f.dispatcher().query(we::GetPersistedStreamingConfigQuery{});
        streams.config.editModeStreaming = true;
        f.dispatcher().execute(streams);
        f.lookFrom(glm::vec3(50000.0f, 0.0f, 0.0f));
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Unloaded && !f.isLoading(); }));
        f.updateFrames(60);
        CHECK(f.stateOf(origin) == SectorState::Loaded);
        CHECK(f.copiesOf(rock) == 1);

        // A save that does not write the sector does not count.
        {
            const LockedFile locked(f.sectorFile(origin));
            CHECK_FALSE(f.save());
        }
        f.updateFrames(60);
        CHECK(f.stateOf(origin) == SectorState::Loaded);

        REQUIRE(f.save());
        REQUIRE(f.updateUntil([&] { return f.stateOf(origin) == SectorState::Unloaded && !f.isLoading(); }));
        CHECK_FALSE(f.alive(rock));
        f.dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});
        CHECK(f.copiesAfterRestart(rock) == 1);
        CHECK(f.liveRoots().size() >= 41);
    }

    TEST_CASE("VK-1950: after an undone delete the sector counts as edited until a save, also when nothing looks different")
    {
        BusyFixture f("VertexForge_VK1950_UndoneLooksSaved");
        const uint64_t parent = f.crowd.front();
        const uint64_t child = f.createChild(parent);
        f.unload(home);
        REQUIRE(f.worldService.loadSector(0, home));
        REQUIRE(f.updateUntil([&] { return f.alive(child); }));
        REQUIRE(f.stateOf(home) == SectorState::Loading);
        uint64_t undone = child;
        int way = 0;
        SUBCASE("a child, and the camera leaves") {}
        SUBCASE("a child, and Play") { way = 1; }
        SUBCASE("a child, and an unload by hand") { way = 2; }
        SUBCASE("a root, and the camera leaves") { undone = parent; }
        const std::string text = f.textOf(undone);
        REQUIRE(f.deleteEntity(f.live(undone))); // the sector still fills, so the file's copy counts as deleted now
        f.undoDelete(text, undone == child ? f.live(parent) : f.sceneRoot());
        REQUIRE(f.settle());
        REQUIRE(f.isLoaded(home));
        CHECK(f.unloadCheck(home).unsavedEdits);
        if (way == 0)
        {
            we::SetStreamingConfigOverrideCommand streams;
            streams.config = f.dispatcher().query(we::GetPersistedStreamingConfigQuery{});
            streams.config.editModeStreaming = true;
            f.dispatcher().execute(streams);
            f.lookFrom(glm::vec3(50000.0f, 0.0f, 0.0f));
            REQUIRE(f.updateUntil([&] { return f.stateOf(origin) == SectorState::Unloaded && !f.isLoading(); }));
            f.updateFrames(20);
            CHECK(f.isLoaded(home));
            REQUIRE(f.save());
            REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Unloaded && !f.isLoading(); }));
            f.dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});
        }
        else if (way == 1)
        {
            f.lookFrom(homePosition);
            f.play();
            REQUIRE(f.updateUntil([&] { return f.alive(parent); }));
            f.updateFrames(3);
            CHECK(f.copiesOf(undone) == 1);
            f.stop();
            REQUIRE(f.settle());
            CHECK(f.copiesOf(undone) == 1);
            CHECK(f.unloadCheck(home).unsavedEdits);
        }
        else
        {
            CHECK_FALSE(f.worldService.unloadSector(0, home));
            REQUIRE(f.save());
            CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
            f.unload(home);
        }
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(undone) == 1);
        CHECK(f.copiesOf(child) == 1);
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1950: a copy that gets old while its sector fills does not come")
    {
        BusyFixture f("VertexForge_VK1950_OldWhileItFills");
        const uint64_t parent = f.crowd.back();
        const uint64_t child = f.createChild(parent);
        REQUIRE(f.startUnload(home) == parent);
        REQUIRE(f.reparent(f.live(child), f.live(f.pebble)));
        REQUIRE(f.worldService.loadSector(0, home));
        REQUIRE(f.updateUntil([&] { return f.alive(f.crowd.front()); }));
        REQUIRE_FALSE(f.alive(parent)); // its turn comes later, and its file was read before what follows
        bool isDeleted = false;
        SUBCASE("the child is deleted") { isDeleted = true; }
        SUBCASE("the child is saved in another sector, which unloads") {}
        if (isDeleted)
        {
            REQUIRE(f.deleteEntity(f.live(child)));
        }
        else
        {
            f.moveTo(f.live(child), glm::vec3(7.0f, 0.0f, 0.0f));
            REQUIRE(f.save());
            REQUIRE(f.worldService.unloadSector(0, origin));
        }
        REQUIRE(f.settle());
        REQUIRE(f.alive(parent));
        CHECK(f.copiesOf(child) == 0);
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(child) == (isDeleted ? 0 : 1));
        CHECK(f.liveRoots().size() == 41);
        if (!isDeleted)
            CHECK(f.registry().get<components::TransformComponent>(f.raw(f.live(child))).position.x == doctest::Approx(7.0f));
    }

    TEST_CASE("VK-1950: nor does a root, but what the file has below it")
    {
        BusyFixture f("VertexForge_VK1950_OldRootWhileItFills");
        for (int i = 0; i < 60; ++i)
            f.createEntity("Crowd", homePosition);
        const uint64_t walker = f.uuidOf(f.createEntity("Walker", homePosition));
        const uint64_t child = f.createChild(walker);
        f.setSpatiallyLoaded(f.live(walker), false);
        REQUIRE(f.deleteEntity(f.live(child))); // never saved, so the unload gives it up
        f.updateFrames(2);
        f.unload(home);
        REQUIRE(f.alive(walker));
        REQUIRE(f.worldService.loadSector(0, home));
        REQUIRE(f.updateUntil([&] { return f.alive(f.crowd.front()); }));
        // It goes into another sector, is saved there, and streams out with it.
        f.setSpatiallyLoaded(f.live(walker), true);
        f.moveTo(f.live(walker), originPosition);
        REQUIRE(f.updateUntil([&] { return f.assigned(walker); }));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, origin));
        f.updateFrames(1);
        REQUIRE_FALSE(f.alive(walker));
        REQUIRE(f.stateOf(home) == SectorState::Loading);
        REQUIRE(f.settle());
        CHECK_FALSE(f.alive(walker));
        CHECK(f.copiesOf(child) == 1);
        CHECK(f.assigned(child));
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(walker) == 1);
        CHECK(f.copiesOf(child) == 1);
        CHECK(f.registry().get<components::TransformComponent>(f.raw(f.live(walker))).position.x ==
              doctest::Approx(originPosition.x));
    }

    TEST_CASE("VK-1950: a sector does not unload a child that a root which stays has given away")
    {
        BusyFixture f("VertexForge_VK1950_GivenAway");
        const uint64_t keeper = f.crowd.front();
        const uint64_t child = f.createChild(keeper);
        int way = -1;
        for (int i = 0; i < 6; ++i)
            SUBCASE(std::to_string(i).c_str()) { way = i; }
        REQUIRE(way >= 0);
        CAPTURE(way);
        // The file has the child only below the keeper, and the keeper is not made from the file while it lives.
        if (way % 3 == 0)
            f.setSpatiallyLoaded(f.live(keeper), false);
        else if (way % 3 == 1)
            f.registry().emplace<components::CameraComponent>(f.raw(f.live(keeper)));
        else
        {
            const auto pinned = f.createEntity("Pinned", originPosition);
            f.setSpatiallyLoaded(pinned, false);
            REQUIRE(f.reparent(f.live(keeper), pinned));
        }
        const bool toRoot = way >= 3;
        REQUIRE(f.reparent(f.live(child), toRoot ? f.sceneRoot() : f.live(f.crowd.back())));
        if (toRoot)
            f.moveTo(f.live(child), homePosition);
        f.updateFrames(3);

        CHECK(f.unloadCheck(home).unsavedEdits);
        CHECK_FALSE(f.worldService.unloadSector(0, home));
        CHECK(f.copiesOf(child) == 1);
        REQUIRE(f.save());
        CHECK(f.unloadCheck(home).refusal.empty());
        f.unload(home);
        CHECK_FALSE(f.alive(child));
        CHECK(f.alive(keeper));
        REQUIRE(f.loadAndWait(home));
        CHECK(f.copiesOf(child) == 1);
        CHECK(f.copiesAfterRestart(child) == 1);
        CHECK(f.copiesOf(keeper) == 1);
    }

    TEST_CASE("VK-1950: a repartition takes children along with their parents")
    {
        BusyFixture f("VertexForge_VK1950_RepartitionFamily");
        const uint64_t lid = f.uuidOf(f.createEntity("Lid", glm::vec3(0.0f, 1.0f, 0.0f), f.live(f.pebble)));
        REQUIRE(f.save());
        world::SectorConfig target;
        target.sectorWorldSize = 50.0f;
        world::RepartitionSummary summary;
        REQUIRE(f.worldService.applyRepartition(0, target, &summary));
        CHECK(f.copiesOf(lid) == 0);
        CHECK(f.liveRoots().empty());
        CHECK(f.copiesAfterRestart(lid) == 1);
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1950: after a save every sector unloads, with everything that is in it")
    {
        BusyFixture f("VertexForge_VK1950_NothingStays");
        const uint64_t rock = f.rockOfTheSceneFile();
        const uint64_t family = f.uuidOf(f.createEntity("Family", homePosition));
        f.createEntity("Child", glm::vec3(1.0f), f.live(family));
        const auto item = f.createEntity("Item", glm::vec3(1.0f), f.live(f.crowd.front()));
        f.registry().emplace<components::UIListItemComponent>(f.raw(item)); // the engine makes these, and no file has them
        REQUIRE(f.updateUntil([&] { return f.assigned(family); }));
        CHECK_FALSE(f.worldService.unloadSector(0, origin));
        REQUIRE(f.save());
        for (int round = 0; round < 3; ++round)
        {
            CAPTURE(round);
            f.unload(origin);
            f.unload(home);
            CHECK(f.liveRoots().empty());
            f.updateFrames(10);
            CHECK(f.stateOf(origin) == SectorState::Unloaded);
            REQUIRE(f.loadAndWait(home));
            REQUIRE(f.loadAndWait(origin));
            REQUIRE(f.settle());
            CHECK(f.liveRoots().size() == 43);
            CHECK(f.copiesOf(rock) == 1);
        }
    }

    TEST_CASE("VK-1950: an entity that was never saved goes with its sector after the question")
    {
        BusyFixture f("VertexForge_VK1950_NeverSaved");
        const uint64_t fresh = f.uuidOf(f.createEntity("Fresh", originPosition));
        REQUIRE(f.updateUntil([&] { return f.assigned(fresh); }));
        const auto check = f.unloadCheck(origin);
        CHECK(check.unsavedEdits); // the question
        CHECK(check.refusal.empty());
        f.unload(origin);
        CHECK_FALSE(f.alive(fresh));
        REQUIRE(f.save());
        CHECK(f.copiesAfterRestart(fresh) == 0);
        CHECK(f.copiesOf(f.pebble) == 1);
    }

    TEST_CASE("VK-1950: without the entity that only the scene file has, its sector unloads")
    {
        BusyFixture f("VertexForge_VK1950_DeleteOnlyCopy");
        const uint64_t rock = f.rockOfTheSceneFile();
        REQUIRE(f.deleteEntity(f.live(rock)));
        REQUIRE(f.save());
        f.unload(origin);
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.copiesOf(rock) == 0);
        CHECK(f.copiesAfterRestart(rock) == 0);
    }

    TEST_CASE("VK-1950: in Play a unit streams out with what a script put under it")
    {
        BusyFixture f("VertexForge_VK1950_PlayStreamsOut");
        const auto before = f.liveRoots();
        f.lookFrom(homePosition);
        f.play();
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Loaded; }));
        const uint64_t unit = f.crowd.front();
        REQUIRE(f.alive(unit));
        const uint64_t flash = f.uuidOf(f.createEntity("Flash", glm::vec3(1.0f), f.live(unit)));
        f.lookFrom(glm::vec3(50000.0f, 0.0f, 0.0f));
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Unloaded && !f.isLoading(); }));
        CHECK_FALSE(f.alive(unit));
        CHECK_FALSE(f.alive(flash));
        f.stop();
        REQUIRE(f.settle());
        CHECK(f.liveRoots() == before);
    }
}
