#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include <algorithm>
#include <initializer_list>

// VK-1953: an entity can leave a sector whose file is not written, e.g. because the sector is unloaded. The file keeps an
// old copy then, and the world file has to say so. An entity that only streamed out must never be taken for one.

using namespace world_test;
using world::SectorState;

namespace
{
    // The world of the last save, without its scene and with no sector loaded.
    void openWorldAlone(OwnershipFixture& f)
    {
        f.sceneGraph->GetRoot().getComponent<components::WorldSectorComponent>().openSectors.clear();
        f.worldService.clearWorld();
        for (const uint64_t uuid : f.liveRoots())
            REQUIRE(f.deleteEntity(f.live(uuid)));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));
    }

    void unload(OwnershipFixture& f, const world::SectorCoord& coord, uint64_t member)
    {
        REQUIRE(f.worldService.unloadSector(0, coord));
        REQUIRE(f.updateUntil([&] { return !f.alive(member); }));
    }
}

TEST_SUITE("WorldOldCopies")
{
    TEST_CASE("VK-1953: an entity that left an unloaded sector does not come back from its file")
    {
        OwnershipFixture f("VertexForge_VK1953_LeftUnloaded");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        const auto camera = f.createEntity("Camera", originPosition);
        f.registry().emplace<components::CameraComponent>(f.raw(camera));
        REQUIRE(f.save());

        bool pinned = true;
        bool savedMeanwhile = false;
        SUBCASE("always loaded for a while") {}
        SUBCASE("always loaded for a while, and saved then") { savedMeanwhile = true; }
        SUBCASE("under an always loaded entity for a while") { pinned = false; }
        SUBCASE("under an always loaded entity for a while, and saved then")
        {
            pinned = false;
            savedMeanwhile = true;
        }

        if (pinned)
            f.setSpatiallyLoaded(rock, false);
        else
            REQUIRE(f.reparent(rock, camera));
        f.updateFrames(1);
        unload(f, origin, pebble);
        REQUIRE(f.alive(rockUuid));
        if (savedMeanwhile)
        {
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 1);
        }

        if (pinned)
            f.setSpatiallyLoaded(rock, true);
        else
            REQUIRE(f.reparent(rock, services::internal::toHandle(f.sceneGraph->GetRoot().getHandle())));
        f.moveTo(rock, homePosition);
        REQUIRE(f.updateUntil([&] { return f.assigned(rockUuid); }));
        REQUIRE(f.save());
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stone}));
        CHECK(f.savedUUIDs(origin) == sorted({rockUuid, pebble})); // the sector was not in memory
        CHECK(f.staleCopiesInWorldFile() == 1);

        openWorldAlone(f);
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.alive(pebble));
        CHECK_FALSE(f.alive(rockUuid));
        REQUIRE(f.loadAndWait(home));
        CHECK(f.positionX(rockUuid) == doctest::Approx(homePosition.x));

        REQUIRE(f.save()); // cleans the file
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stone}));
        CHECK(f.staleCopiesInWorldFile() == 0);
    }

    TEST_CASE("VK-1950: an entity that streams again leaves the sector that was read while it did not")
    {
        OwnershipFixture f("VertexForge_VK1950_StreamsAgain");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        REQUIRE(f.save());

        f.setSpatiallyLoaded(rock, false);
        f.updateFrames(1);
        unload(f, origin, pebble);
        REQUIRE(f.loadAndWait(origin)); // its file still has Rock
        f.setSpatiallyLoaded(rock, true);
        f.moveTo(rock, homePosition);
        REQUIRE(f.updateUntil([&] { return f.assigned(rockUuid); }));
        f.checkOnlyIn(rockUuid, home);

        REQUIRE(f.save());
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stone}));
        CHECK(f.staleCopiesInWorldFile() == 0);
        unload(f, origin, pebble);
        CHECK(f.alive(rockUuid));
    }

    TEST_CASE("VK-1950: an entity that was read while it never streamed can be put under another one and deleted")
    {
        OwnershipFixture f("VertexForge_VK1950_ListedChild");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        const auto stone = f.createEntity("Stone", homePosition);
        REQUIRE(f.save());
        f.setSpatiallyLoaded(rock, false);
        f.updateFrames(1);
        unload(f, origin, pebble);
        REQUIRE(f.loadAndWait(origin)); // its file still has Rock

        REQUIRE(f.reparent(rock, stone));
        CHECK(f.listings(rockUuid).empty()); // it goes with Stone now
        bool deleted = true;
        SUBCASE("deleted then") { REQUIRE(f.deleteEntity(rock)); }
        SUBCASE("not deleted") { deleted = false; }
        REQUIRE(f.save());
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        f.reopen();
        REQUIRE(f.loadAndWait(origin));
        REQUIRE(f.loadAndWait(home));
        CHECK(f.alive(rockUuid) != deleted);
    }

    TEST_CASE("VK-1950: a sector with an entity that only the scene file has is not unloaded by hand")
    {
        OwnershipFixture f("VertexForge_VK1950_OnlyInScene");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t moss = f.uuidOf(f.createEntity("Moss", glm::vec3(0.0f), rock));
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));

        world::SectorCoord sector = origin;
        SUBCASE("the sector's own copy is an old one")
        {
            REQUIRE(f.save());
            f.setSpatiallyLoaded(rock, false);
            f.updateFrames(1);
            unload(f, origin, pebble);
            REQUIRE(f.save());
            REQUIRE(f.staleCopiesInWorldFile() == 2); // with Moss
            f.setSpatiallyLoaded(rock, true);
        }
        SUBCASE("it was moved there, and the scene was opened again")
        {
            REQUIRE(f.save());
            unload(f, home, stone);
            f.moveTo(rock, homePosition);
            REQUIRE(f.save()); // before the sector is loaded
            REQUIRE(f.savedRoots() == Uuids{rockUuid});
            f.reopen();
            sector = home;
        }
        SUBCASE("the sector's file could not be written")
        {
            REQUIRE(f.deleteEntity(rock));
            REQUIRE(f.save());
            const auto again = f.createEntity("Rock", originPosition);
            f.updateFrames(1);
            {
                const LockedFile locked(f.sectorFile(origin));
                REQUIRE_FALSE(f.save());
            }
            CHECK(f.unloadCheck(origin).refusal.find("'Rock' is only in the scene file") != std::string::npos);
            CHECK_FALSE(f.worldService.unloadSector(0, origin));
            REQUIRE(f.save());
            CHECK(f.unloadCheck(origin).refusal.empty());
            unload(f, origin, f.uuidOf(again));
            return;
        }

        REQUIRE(f.updateUntil([&] { return f.assigned(rockUuid); }));
        CHECK(f.unloadCheck(sector).refusal.find("'Rock' is only in the scene file") != std::string::npos);
        CHECK_FALSE(f.worldService.unloadSector(0, sector));
        REQUIRE(f.alive(rockUuid));

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.staleCopiesInWorldFile() == 0);
        CHECK(f.unloadCheck(sector).refusal.empty());
        unload(f, sector, rockUuid);
        REQUIRE(f.save());
        f.reopen();
        REQUIRE(f.loadAndWait(sector));
        CHECK(f.alive(rockUuid));
        CHECK(f.alive(moss));
    }

    TEST_CASE("VK-1950: a delete in a sector that still spawns or unloads, and its undo")
    {
        OwnershipFixture f("VertexForge_VK1950_DeleteHalfway");
        f.createWorld();
        Uuids crowd;
        for (int i = 0; i < 40; ++i) // more than one frame spawns or unloads
            crowd.push_back(f.uuidOf(f.createEntity("Crowd", homePosition)));
        REQUIRE(f.save());

        uint64_t gone = 0;
        std::string json;
        const auto remove = [&](uint64_t uuid)
        {
            REQUIRE(f.stateOf(home) != SectorState::Loaded);
            gone = uuid;
            events::scene::CopyEntityToJsonQuery copy;
            copy.entity = f.live(uuid);
            json = f.dispatcher().query(copy);
            REQUIRE(f.deleteEntity(f.live(uuid)));
        };
        const auto undo = [&]
        {
            events::scene::InstantiateEntityFromJsonCommand command;
            command.jsonText = json;
            command.restoresDeleted = true;
            const auto entity = f.dispatcher().execute(command);
            REQUIRE(entity.has_value());
            REQUIRE(f.uuidOf(*entity) == gone);
        };
        const auto openHalfway = [&]
        {
            f.open(f.scenePath());
            REQUIRE(f.updateUntil([&] { return f.alive(crowd.front()); }));
            REQUIRE_FALSE(f.alive(crowd.back()));
        };

        bool stays = false;
        SUBCASE("it has spawned, the others have not")
        {
            openHalfway();
            remove(crowd.front());
        }
        SUBCASE("it has spawned, the others have not, and the delete is undone at once")
        {
            openHalfway();
            remove(crowd.front());
            undo();
            stays = true;
        }
        SUBCASE("it has spawned, and the scene is saved and opened at once")
        {
            openHalfway();
            remove(crowd.front());
            REQUIRE(f.save());
            f.reopen();
        }
        SUBCASE("it has spawned, and Play starts and stops")
        {
            openHalfway();
            remove(crowd.front());
            f.play();
            f.updateFrames(2);
            f.stop();
        }
        SUBCASE("it came with the scene, and the sector was about to spawn it")
        {
            f.writeOldScene();
            f.open(f.scenePath());
            REQUIRE(f.worldService.loadSector(0, home));
            REQUIRE(f.updateUntil([&] { return f.streaming().pendingEntitySpawns > 0; }));
            remove(crowd.back());
            SUBCASE("") {}
            SUBCASE("undone at once")
            {
                undo();
                stays = true;
            }
        }
        SUBCASE("the sector unloads and loads again, and the delete is undone at once")
        {
            REQUIRE(f.worldService.unloadSector(0, home));
            f.updateFrames(1);
            REQUIRE(f.worldService.loadSector(0, home));
            remove(crowd.back());
            undo();
            stays = true;
        }
        SUBCASE("the sector unloads and loads again, and the delete is undone then")
        {
            REQUIRE(f.worldService.unloadSector(0, home));
            f.updateFrames(1);
            REQUIRE(f.worldService.loadSector(0, home));
            remove(crowd.back());
            REQUIRE(f.updateUntil([&] { return f.isLoaded(home); }));
            CHECK_FALSE(f.alive(gone));
            undo();
            stays = true;
        }

        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.updateUntil([&] { return f.fileStatus().waitingEntities == 0 && !f.isLoading(); }));
        CHECK(f.alive(gone) == stays);
        CHECK(f.listings(gone).size() == (stays ? 1 : 0));
        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(std::ranges::count(f.savedUUIDs(home), gone) == (stays ? 1 : 0));
        CHECK(f.savedUUIDs(home).size() == (stays ? 40 : 39));
        CHECK(f.staleCopiesInWorldFile() == 0);
        f.reopen();
        REQUIRE(f.loadAndWait(home));
        CHECK(f.alive(gone) == stays);
    }

    TEST_CASE("VK-1953: an entity that was deleted while its old sector was unloaded stays deleted")
    {
        OwnershipFixture f("VertexForge_VK1953_DeletedUnloaded");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const auto moss = f.createEntity("Moss", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t mossUuid = f.uuidOf(moss);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.save());

        f.setSpatiallyLoaded(rock, false);
        REQUIRE(f.reparent(moss, rock));
        f.updateFrames(1);
        unload(f, origin, pebble);
        REQUIRE(f.deleteEntity(rock)); // and Moss with it
        CHECK(f.fileStatus().settingsEdited);

        SUBCASE("saved") { REQUIRE(f.save()); }
        SUBCASE("saved twice, with a session in between")
        {
            REQUIRE(f.save());
            f.reopen();
            REQUIRE(f.save());
        }
        SUBCASE("the sector is loaded again before the save")
        {
            REQUIRE(f.loadAndWait(origin));
            CHECK_FALSE(f.alive(rockUuid));
            CHECK_FALSE(f.alive(mossUuid));
            unload(f, origin, pebble);
            REQUIRE(f.save());
        }
        CHECK(f.staleCopiesInWorldFile() == 2);

        f.reopen();
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.liveRoots() == Uuids{pebble});
        CHECK_FALSE(f.alive(mossUuid));
        REQUIRE(f.save());
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        CHECK(f.staleCopiesInWorldFile() == 0);
    }

    TEST_CASE("VK-1953: a delete in a loaded sector is given up with the sector's other edits")
    {
        OwnershipFixture f("VertexForge_VK1953_DeleteGivenUp");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t moss = f.uuidOf(f.createEntity("Moss", glm::vec3(0.0f), rock));
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.save());

        REQUIRE(f.deleteEntity(rock));
        unload(f, origin, pebble); // without a save
        REQUIRE(f.save());
        CHECK(f.staleCopiesInWorldFile() == 0);
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.liveRoots() == sorted({rockUuid, pebble}));
        CHECK(f.alive(moss));
    }

    TEST_CASE("VK-1953: saving with unloaded sectors keeps every entity in exactly one file")
    {
        OwnershipFixture f("VertexForge_VK1953_Unloaded");
        f.createWorld();
        const std::vector<world::SectorCoord> coords{origin, home, world::SectorCoord(4, 4), world::SectorCoord(-3, 0)};
        std::vector<Uuids> members;
        for (const auto& coord : coords)
        {
            const glm::vec3 position(coord.x * 100.0f + 50.0f, 0.0f, coord.z * 100.0f + 50.0f);
            const auto rock = f.createEntity("Rock", position);
            const auto cart = f.createEntity("Cart", position);
            f.setDynamic(cart);
            f.createEntity("Wheel", glm::vec3(1.0f), cart);
            members.push_back(sorted({f.uuidOf(rock), f.uuidOf(cart)}));
        }
        REQUIRE(f.save());
        std::vector<std::string> bytes;
        for (const auto& coord : coords)
            bytes.push_back(bytesOf(f.sectorFile(coord)));

        const auto everythingIsThere = [&]
        {
            CHECK(f.savedRoots().empty());
            CHECK(f.staleCopiesInWorldFile() == 0);
            for (std::size_t i = 0; i < coords.size(); ++i)
            {
                CAPTURE(i);
                CHECK(f.savedUUIDs(coords[i]) == members[i]);
                CHECK(bytesOf(f.sectorFile(coords[i])) == bytes[i]);
            }
        };

        // Two stay loaded, two do not.
        unload(f, coords[2], members[2][0]);
        unload(f, coords[3], members[3][0]);
        REQUIRE(f.save());
        everythingIsThere();
        SUBCASE("nothing in between") {}
        SUBCASE("after another session") { f.reopen(); }
        SUBCASE("after Play and Stop")
        {
            f.lookFrom(homePosition);
            f.play();
            f.updateFrames(20);
            f.stop();
            f.updateFrames(20);
        }
        unload(f, coords[0], members[0][0]);
        unload(f, coords[1], members[1][0]);
        REQUIRE(f.save());
        everythingIsThere();

        f.reopen();
        CHECK(f.liveRoots().empty());
        for (const auto& coord : coords)
            REQUIRE(f.loadAndWait(coord));
        CHECK(f.liveRoots().size() == 8);
        REQUIRE(f.save());
        everythingIsThere();
    }

    TEST_CASE("VK-1953: the old copy is the only one on disk until the scene file has the entity")
    {
        OwnershipFixture f("VertexForge_VK1953_SceneNotSaved");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.worldService.saveWorld());
        f.setSpatiallyLoaded(rock, false);
        f.updateFrames(1);
        unload(f, origin, pebble);

        REQUIRE(f.worldService.saveWorld()); // the scene has no file yet
        CHECK(f.staleCopiesInWorldFile() == 0);
        REQUIRE(f.save());
        CHECK(f.savedRoots() == Uuids{f.uuidOf(rock)});
        CHECK(f.staleCopiesInWorldFile() == 1);
    }

    TEST_CASE("VK-1953: what an editor window has open says nothing about the scene's entity")
    {
        OwnershipFixture f("VertexForge_VK1953_Sandbox");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", originPosition));
        REQUIRE(f.save());
        unload(f, origin, rock);

        const auto preview = f.createEntity("Rock", homePosition);
        f.registry().emplace<components::PreviewSandboxTagComponent>(f.raw(preview));
        scene::Entity(f.raw(preview)).addOrReplaceComponent<components::UUIDComponent>(rock);
        REQUIRE(f.alive(rock));
        REQUIRE(f.save());
        CHECK(f.staleCopiesInWorldFile() == 0);
        REQUIRE(f.deleteEntity(preview));
        REQUIRE(f.save());
        CHECK(f.staleCopiesInWorldFile() == 0);
    }

    TEST_CASE("VK-1953: an entity that is moved while its sector unloads goes with the sector")
    {
        OwnershipFixture f("VertexForge_VK1953_MovedWhileUnloading");
        f.createWorld();
        Uuids rocks;
        for (int i = 0; i < 40; ++i)
            rocks.push_back(f.uuidOf(f.createEntity("Rock", homePosition)));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", originPosition));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, home));
        f.updateFrames(1); // destroys some of them
        const auto left = std::ranges::find_if(rocks, [](uint64_t uuid) { return OwnershipFixture::alive(uuid); });
        REQUIRE(left != rocks.end());

        f.moveTo(f.live(*left), originPosition);
        REQUIRE(f.save());
        f.updateFrames(20);
        f.moveTo(f.live(stone), originPosition + glm::vec3(1.0f, 0.0f, 0.0f));
        REQUIRE(f.save());
        CHECK(f.savedUUIDs(home) == sorted(rocks));
        CHECK(f.savedUUIDs(origin) == Uuids{stone});
        CHECK(f.staleCopiesInWorldFile() == 0);
        REQUIRE(f.loadAndWait(home));
        CHECK(f.liveRoots().size() == 41);
    }

    TEST_CASE("VK-1953: an entity that two files have and nobody marked is reported")
    {
        const LoggedErrors log;
        const auto warnings = [&] { return log.count("entities that the file of another sector has", util::LogLevel::Warning); };
        OwnershipFixture f("VertexForge_VK1953_Unmarked");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.save());
        // As a build from before this fix left it.
        std::vector<nlohmann::json> entities;
        REQUIRE(world::WorldSectorSerialization::loadSector(f.sectorFile(origin), entities));
        entities.push_back(f.savedEntity(f.sectorFile(home), rock));
        REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(origin, entities, {}, f.sectorFile(origin)));

        openWorldAlone(f);
        REQUIRE(f.loadAndWait(home));
        CHECK(warnings() == 0);
        REQUIRE(f.loadAndWait(origin));
        CHECK(warnings() == 1);
        CHECK(log.count("'Rock'", util::LogLevel::Warning) == 1);
        f.checkOnlyIn(rock, home);

        CHECK(f.fileStatus().settingsEdited); // it asks for a save, or the next session finds them in another order
        unload(f, origin, pebble);
        REQUIRE(f.save());
        CHECK(f.staleCopiesInWorldFile() == 1);
        openWorldAlone(f);
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.liveRoots() == Uuids{pebble});
        CHECK(warnings() == 1);
    }

    // ---- A scene file with copies: from before VK-1950, or of entities that wait for their sector ----

    TEST_CASE("VK-1953: an entity that came with the scene may have a copy in a file that nobody read yet")
    {
        OwnershipFixture f("VertexForge_VK1953_CameWithScene");
        f.createWorld();
        const uint64_t cart = f.uuidOf(f.createEntity("Cart", originPosition));
        const uint64_t crate = f.uuidOf(f.createEntity("Crate", homePosition));
        const uint64_t lid = f.uuidOf(f.createEntity("Lid", glm::vec3(1.0f), f.live(crate)));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        REQUIRE(f.save());
        f.writeOldScene();
        f.open(f.scenePath()); // everything is alive, and no sector file was read

        SUBCASE("deleted before that")
        {
            REQUIRE(f.deleteEntity(f.live(crate)));
            CHECK(f.fileStatus().settingsEdited);
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 2); // the lid too
            openWorldAlone(f);
            REQUIRE(f.loadAndWait(home));
            CHECK(f.liveRoots() == Uuids{stone});
            CHECK_FALSE(f.alive(lid));
        }
        SUBCASE("put under another entity before that")
        {
            REQUIRE(f.reparent(f.live(crate), f.live(cart)));
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 2);
            REQUIRE(f.updateUntil([&] { return f.assigned(cart) && f.assigned(stone); }));
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 0);
            CHECK(f.savedUUIDs(home) == Uuids{stone});
            CHECK(f.savedUUIDs(origin) == Uuids{cart});
        }
        SUBCASE("saved while it waits for that very sector")
        {
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 0);
        }
        SUBCASE("the file was read, and does not have it")
        {
            REQUIRE(f.updateUntil([&] { return f.assigned(crate) && f.assigned(cart); }));
            f.moveTo(f.live(stone), originPosition);
            REQUIRE(f.save());
            REQUIRE(f.savedUUIDs(home) == Uuids{crate});
            REQUIRE(f.worldService.unloadSector(0, home));
            REQUIRE(f.updateUntil([&] { return !f.alive(crate); }));
            REQUIRE(f.deleteEntity(f.live(stone)));
            REQUIRE(f.save());
            CHECK(f.staleCopiesInWorldFile() == 0);
        }
    }

    TEST_CASE("VK-1953: a removed grid shifts what is known about unread files")
    {
        OwnershipFixture f("VertexForge_VK1953_GridRemoved");
        f.createWorld();
        for (const char* name : {"Empty", "Clutter"})
        {
            events::world::AddWorldGridCommand grid;
            grid.name = name;
            grid.sectorConfig.sectorWorldSize = 50.0f;
            REQUIRE(f.dispatcher().execute(grid) > 0);
        }
        const uint64_t bush = f.uuidOf(f.createEntity("Bush", originPosition));
        events::scene::SetEntityStreamingGridCommand toClutter;
        toClutter.entity = f.live(bush);
        toClutter.gridIndex = 2;
        REQUIRE(f.dispatcher().execute(toClutter));
        f.updateFrames(1);
        REQUIRE(f.save());
        f.writeOldScene();
        f.open(f.scenePath());

        REQUIRE(f.worldService.removeGrid(1) == "");
        f.setSpatiallyLoaded(f.live(bush), false);
        REQUIRE(f.save());
        const auto copies = f.worldFile().staleCopies;
        REQUIRE(copies.size() == 1);
        CHECK(copies[0].entity == bush);
        CHECK(copies[0].gridIndex == 1);
    }
}
