#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include <initializer_list>
#include <optional>

// VK-1950: in World mode a root entity is in one file: the file of its sector, or the scene file while no sector file has
// it as it is now. Save Scene and Save World write both. VK-1947: a closed world stays closed. VK-1948: an entity under
// another one is saved once. With the real scene, world and editor-mode services.

using namespace world_test;
using world::SectorState;

TEST_SUITE("SceneWorldOwnership")
{
    TEST_CASE("VK-1950: Save Scene writes the world too, and each entity is in one file")
    {
        OwnershipFixture f("VertexForge_VK1950_OneFile");
        f.createWorld();
        const auto camera = f.createEntity("Camera", homePosition);
        f.registry().emplace<components::CameraComponent>(f.raw(camera));
        const auto sun = f.createEntity("Sun", homePosition);
        f.registry().emplace<components::DirectionalLightComponent>(f.raw(sun));
        const auto pinned = f.createEntity("Pinned", homePosition);
        f.setSpatiallyLoaded(pinned, false);
        const auto player = f.createEntity("Player", homePosition);
        const auto eyes = f.createEntity("Eyes", glm::vec3(0.0f), player);
        f.registry().emplace<components::CameraComponent>(f.raw(eyes)).isPrimary = true;
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", originPosition));

        REQUIRE(f.save());
        const Uuids unspatial = sorted({f.uuidOf(camera), f.uuidOf(sun), f.uuidOf(pinned), f.uuidOf(player)});
        CHECK(f.savedRoots() == unspatial);
        CHECK(f.savedUUIDs(home) == Uuids{rock});
        CHECK(f.savedUUIDs(origin) == Uuids{stone});
        CHECK(f.fileStatus().unsavedEntities == 0);

        const Uuids before = f.liveRoots();
        f.reopen();
        CHECK(f.liveRoots() == before);
        CHECK(f.isLoaded(home));
        CHECK_FALSE(f.dirty(home));
        CHECK_FALSE(f.dirty(origin));
    }

    TEST_CASE("VK-1950: Save World and Save Scene write the same files")
    {
        OwnershipFixture f("VertexForge_VK1950_SameFiles");
        f.createWorld();
        const auto rock = f.createEntity("Rock", homePosition);
        f.createEntity("Pinned", originPosition);
        REQUIRE(f.save());

        f.moveTo(rock, homePosition + glm::vec3(5.0f, 0.0f, 0.0f));
        f.createEntity("New", originPosition);
        REQUIRE(f.dispatcher().execute(we::SaveWorldCommand{}));
        const std::string scene = bytesOf(f.scenePath());
        const std::string world = bytesOf(f.worldPath());
        const std::string sector = bytesOf(f.sectorFile(home));
        CHECK(f.savedPositionX(f.sectorFile(home), f.uuidOf(rock)) == doctest::Approx(homePosition.x + 5.0f));
        CHECK(f.savedRoots().empty());

        REQUIRE(f.save());
        CHECK(bytesOf(f.scenePath()) == scene);
        CHECK(bytesOf(f.worldPath()) == world);
        CHECK(bytesOf(f.sectorFile(home)) == sector);
    }

    TEST_CASE("VK-1950: a save that stops halfway loses no entity and no edit")
    {
        OwnershipFixture f("VertexForge_VK1950_Halfway");
        f.createWorld();
        const world::SectorCoord fresh(4, 4);
        const auto rock = f.createEntity("Rock", originPosition);
        const auto stone = f.createEntity("Stone", homePosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t stoneUuid = f.uuidOf(stone);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.save());

        const float newX = homePosition.x + 7.0f;
        f.moveTo(rock, glm::vec3(newX, 0.0f, homePosition.z)); // to another sector
        f.moveTo(stone, glm::vec3(newX, 0.0f, homePosition.z));
        const uint64_t added = f.uuidOf(f.createEntity("Added", glm::vec3(450.0f, 0.0f, 450.0f)));
        f.updateFrames(1);

        std::string blocked;
        SUBCASE("the file of the old sector cannot be written") { blocked = f.sectorFile(origin); }
        SUBCASE("the file of the new sector cannot be written") { blocked = f.sectorFile(home); }
        SUBCASE("the world file cannot be written") { blocked = f.worldPath(); }
        {
            const LockedFile locked(blocked);
            CHECK_FALSE(f.save());
        }

        const Uuids all = sorted({rockUuid, stoneUuid, pebble, added});
        // A second round finds what the failed save left behind.
        for (int session = 0; session < 2; ++session)
        {
            CAPTURE(session);
            f.reopen();
            CHECK(f.liveRoots() == all);
            CHECK(f.positionX(rockUuid) == doctest::Approx(newX));
            CHECK(f.positionX(stoneUuid) == doctest::Approx(newX));
            f.checkOnlyIn(rockUuid, home);
            f.checkOnlyIn(added, fresh);
        }

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stoneUuid}));
        CHECK(f.savedUUIDs(fresh) == Uuids{added});
        CHECK(f.staleCopiesInWorldFile() == 0);
    }

    TEST_CASE("VK-1953: an old copy in a file that could not be written never comes back")
    {
        OwnershipFixture f("VertexForge_VK1953_StaleCopy");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        REQUIRE(f.save());

        f.moveTo(rock, homePosition);
        f.updateFrames(1);
        {
            const LockedFile locked(f.sectorFile(origin));
            CHECK_FALSE(f.save());
        }
        REQUIRE(f.savedUUIDs(origin) == sorted({rockUuid, pebble}));
        REQUIRE(f.savedUUIDs(home) == sorted({rockUuid, stone}));
        CHECK(f.staleCopiesInWorldFile() == 1);

        // The next session, with one of the two sectors in memory only.
        f.sceneGraph->GetRoot().getComponent<components::WorldSectorComponent>().openSectors.clear();
        f.worldService.clearWorld();
        for (const uint64_t uuid : {rockUuid, pebble, stone})
            REQUIRE(f.deleteEntity(f.live(uuid)));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        SUBCASE("the sector with the old copy is read first")
        {
            REQUIRE(f.loadAndWait(origin));
            CHECK(f.alive(pebble));
            CHECK_FALSE(f.alive(rockUuid));
            REQUIRE(f.loadAndWait(home));
        }
        SUBCASE("the sector with the entity is read first")
        {
            REQUIRE(f.loadAndWait(home));
            REQUIRE(f.loadAndWait(origin));
        }
        CHECK(f.positionX(rockUuid) == doctest::Approx(homePosition.x));
        f.checkOnlyIn(rockUuid, home);

        // The next save repairs the file, although nobody edited its sector.
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(origin) == Uuids{pebble});
        CHECK(f.staleCopiesInWorldFile() == 0);
    }

    TEST_CASE("VK-1950: the edits of a sector that cannot be saved stay in the scene file")
    {
        OwnershipFixture f("VertexForge_VK1950_Incomplete");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        const uint64_t tower = f.uuidOf(f.createEntity("Tower", homePosition));
        REQUIRE(f.save());
        const std::string file = f.sectorFile(home);
        std::vector<nlohmann::json> entities;
        REQUIRE(world::WorldSectorSerialization::loadSector(file, entities));
        for (auto& entity : entities)
        {
            if (entity.at("uuid").get<uint64_t>() == tower)
                entity["name"] = 5; // the deserializer throws
        }
        REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(home, entities, {}, file));
        const std::string broken = bytesOf(file);

        f.reopen();
        REQUIRE(f.alive(rock));
        REQUIRE_FALSE(f.alive(tower));
        f.moveTo(f.live(rock), homePosition + glm::vec3(9.0f, 0.0f, 0.0f));
        CHECK_FALSE(f.save());
        CHECK(bytesOf(file) == broken);
        CHECK(f.savedRoots() == Uuids{rock});
        CHECK(f.savedRootX(rock) == doctest::Approx(homePosition.x + 9.0f));

        f.open(f.scenePath());
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Loaded; }));
        CHECK(f.positionX(rock) == doctest::Approx(homePosition.x + 9.0f));
        CHECK(f.liveRoots() == Uuids{rock});
    }

    TEST_CASE("VK-1950: a scene saved without its world keeps every edit")
    {
        OwnershipFixture f("VertexForge_VK1950_SceneOnly");
        f.createWorld();
        const auto rock = f.createEntity("Rock", homePosition);
        const auto cart = f.createEntity("Cart", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t cartUuid = f.uuidOf(cart);
        f.setDynamic(cart);
        REQUIRE(f.save());
        const std::string file = f.sectorFile(home);
        const std::string before = bytesOf(file);

        f.moveTo(rock, homePosition + glm::vec3(3.0f, 0.0f, 0.0f));
        f.registry().get<components::TransformComponent>(f.raw(cart)).position.x += 4.0f; // announced to nobody
        const uint64_t added = f.uuidOf(f.createEntity("Added", homePosition));
        REQUIRE(f.save(false));
        CHECK(bytesOf(file) == before);
        CHECK(f.savedRoots() == sorted({rockUuid, cartUuid, added}));
        CHECK(f.unloadCheck(home).unsavedEdits);
        CHECK(f.unloadCheck(origin).unsavedEdits); // the scene file has the cart, its sector's file does not

        f.reopen();
        CHECK(f.liveRoots() == sorted({rockUuid, cartUuid, added}));
        CHECK(f.positionX(rockUuid) == doctest::Approx(homePosition.x + 3.0f));
        CHECK(f.positionX(cartUuid) == doctest::Approx(originPosition.x + 4.0f));
        CHECK(f.dirty(home));
        CHECK(f.unloadCheck(origin).unsavedEdits);

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, added}));
        CHECK_FALSE(f.unloadCheck(origin).unsavedEdits);
    }

    TEST_CASE("VK-1950: the entities of an old scene file join their sectors, and the scene's version wins")
    {
        const LoggedErrors log;
        const auto warnings = [&] { return log.count("in the scene differs from its copy", util::LogLevel::Warning); };
        OwnershipFixture f("VertexForge_VK1950_OldScene");
        f.createWorld();
        const auto rock = f.createEntity("Rock", homePosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", originPosition));
        REQUIRE(f.save());
        f.registry().get<components::TransformComponent>(f.raw(rock)).position.x += 6.0f;
        f.writeOldScene();
        REQUIRE(f.savedRoots() == sorted({rockUuid, stone}));

        f.reopen(); // nothing was asked to load a sector
        CHECK(f.isLoaded(home));
        CHECK(f.isLoaded(origin));
        CHECK(f.liveRoots() == sorted({rockUuid, stone}));
        CHECK(f.positionX(rockUuid) == doctest::Approx(homePosition.x + 6.0f));
        CHECK(warnings() == 1);
        CHECK(log.count("'Rock'", util::LogLevel::Warning) == 1);

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedPositionX(f.sectorFile(home), rockUuid) == doctest::Approx(homePosition.x + 6.0f));
        f.reopen();
        CHECK(warnings() == 1);
    }

    TEST_CASE("VK-1950: opening a scene loads the sectors that were loaded when it was saved")
    {
        OwnershipFixture f("VertexForge_VK1950_OpenSectors");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", originPosition));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, origin));
        REQUIRE(f.updateUntil([&] { return !f.alive(stone); }));
        REQUIRE(f.save());

        SUBCASE("in Edit")
        {
            f.reopen();
            CHECK(f.isLoaded(home));
            CHECK(f.stateOf(origin) == SectorState::Unloaded);
            CHECK(f.liveRoots() == Uuids{rock});
        }
        SUBCASE("in Play the camera decides")
        {
            f.lookFrom(glm::vec3(-5000.0f, 0.0f, 0.0f));
            f.play();
            f.open(f.scenePath());
            f.updateFrames(20);
            CHECK(f.stateOf(home) == SectorState::Unloaded);
            CHECK_FALSE(f.alive(rock));
            f.stop();
        }
    }

    TEST_CASE("VK-1950: Play and Stop keep every entity, saved or not")
    {
        OwnershipFixture f("VertexForge_VK1950_Snapshot");
        f.createWorld();
        f.createEntity("Rock", homePosition);
        f.createEntity("Stone", originPosition);
        REQUIRE(f.save());
        f.createEntity("New", homePosition);
        f.updateFrames(1);
        const Uuids all = f.liveRoots();
        REQUIRE(all.size() == 3);

        const auto snapshot = serialization::SceneSerialization::createSnapshot(*f.sceneGraph);
        CHECK(snapshot.at("root").at("children").size() == 3);
        f.play();
        f.updateFrames(5);
        f.stop();
        REQUIRE(f.updateUntil([&] { return !f.isLoading(); }));
        CHECK(f.liveRoots() == all);
        CHECK(f.isLoaded(home));
        CHECK(f.isLoaded(origin));
    }

    TEST_CASE("VK-1950: what the engine or an editor window made is in no file and no sector")
    {
        OwnershipFixture f("VertexForge_VK1950_EngineMade");
        const auto addTagged = [&f](const char* name, bool isProxy)
        {
            const auto entity = f.createEntity(name, homePosition);
            if (isProxy)
                f.registry().emplace<components::HLODProxyComponent>(f.raw(entity));
            else
                f.registry().emplace<components::PreviewSandboxTagComponent>(f.raw(entity));
            return f.uuidOf(entity);
        };
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        const uint64_t proxy = addTagged("Proxy", true);
        const uint64_t prefab = addTagged("Prefab", false);

        f.createWorld(); // sweeps the scene
        CHECK(f.listings(proxy).empty());
        CHECK(f.listings(prefab).empty());
        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == Uuids{rock});
        CHECK(serialization::SceneSerialization::createSnapshot(*f.sceneGraph).at("root").at("children").size() == 1);

        f.worldService.clearWorld();
        REQUIRE(f.worldService.loadWorld(f.worldPath())); // queues the scene
        REQUIRE(f.updateUntil([&] { return f.assigned(rock); }));
        CHECK(f.listings(proxy).empty());
        CHECK(f.listings(prefab).empty());
    }

    TEST_CASE("VK-1950: Play streams the dynamic entities of a saved sector in, and keeps them after that")
    {
        OwnershipFixture f("VertexForge_VK1950_DynamicPlay");
        f.createWorld();
        const auto cart = f.createEntity("Cart", homePosition);
        const uint64_t uuid = f.uuidOf(cart);
        f.setDynamic(cart);
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        REQUIRE(f.save());

        f.lookFrom(glm::vec3(-5000.0f, 0.0f, 0.0f));
        f.play();
        CHECK_FALSE(f.alive(uuid)); // as in the exported game
        f.updateFrames(5);
        CHECK_FALSE(f.alive(uuid));

        f.lookFrom(homePosition);
        REQUIRE(f.updateUntil([&] { return f.alive(uuid); }));
        f.lookFrom(glm::vec3(-5000.0f, 0.0f, 0.0f));
        REQUIRE(f.updateUntil([&] { return !f.alive(rock); }));
        f.updateFrames(5);
        CHECK(f.alive(uuid));
        f.stop();
    }

    // ---- VK-1947 ----

    TEST_CASE("VK-1950: a flattened world gives its files up only when the scene file has everything")
    {
        OwnershipFixture f("VertexForge_VK1950_FlattenOrder");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", originPosition));
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(stone); }));
        const std::string stoneFile = f.sectorFile(home);
        const fs::path backup = f.project / "sectors.bak";

        std::optional<events::world::WorldFlattenedNotification> flattened;
        f.dispatcher().subscribe<events::world::WorldFlattenedNotification>(
            [&](const events::world::WorldFlattenedNotification& done) { flattened = done; });

        SUBCASE("it has")
        {
            bool seen = false;
            f.dispatcher().subscribe<events::scene::SceneSavedNotification>(
                [&](const events::scene::SceneSavedNotification&)
                {
                    if (f.worldService.isWorldMode())
                        return; // the save before
                    seen = true;
                    CHECK(f.savedRoots() == sorted({rock, stone}));
                    CHECK(fs::exists(stoneFile));
                    CHECK(fs::exists(f.worldPath()));
                });
            REQUIRE(f.worldService.convertWorldToFlat());
            CHECK(seen);
            REQUIRE(flattened);
            CHECK(flattened->sceneSaved);
            CHECK(fs::path(flattened->backupDirectory) == backup);
            CHECK_FALSE(fs::exists(stoneFile));
            CHECK_FALSE(fs::exists(f.worldPath()));
        }
        SUBCASE("it cannot be written")
        {
            std::optional<LockedFile> locked;
            f.dispatcher().subscribe<events::world::WorldClosedNotification>(
                [&](const events::world::WorldClosedNotification&) { locked.emplace(f.scenePath()); });
            REQUIRE(f.worldService.convertWorldToFlat());
            locked.reset();
            REQUIRE(flattened);
            CHECK_FALSE(flattened->sceneSaved);
            CHECK(flattened->backupDirectory.empty());
            CHECK(f.liveRoots() == sorted({rock, stone}));
            CHECK_FALSE(fs::exists(backup));

            // The editor ends here: the scene file still names the world, and that is complete.
            f.reopen();
            CHECK(f.worldService.isWorldMode());
            REQUIRE(f.loadAndWait(home));
            CHECK(f.liveRoots() == sorted({rock, stone}));
        }
    }

    TEST_CASE("VK-1950: a new world whose scene cannot be saved says so")
    {
        OwnershipFixture f("VertexForge_VK1950_CreateSceneLocked");
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        REQUIRE(f.save());
        events::world::CreateWorldCommand create;
        create.name = "Test";
        create.filePath = f.worldPath();
        create.sectorConfig.sectorWorldSize = 100.0f;
        const LoggedErrors log;
        const char* message = "Save the scene again.";
        {
            const LockedFile locked(f.scenePath());
            CHECK(f.dispatcher().execute(create));
        }
        CHECK(log.count(message, util::LogLevel::Warning) == 1);
        CHECK(f.savedRoots() == Uuids{rock}); // as before
        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == Uuids{rock});
    }

    TEST_CASE("VK-1947: a closed world stays closed, also when its file has the scene's name")
    {
        OwnershipFixture f("VertexForge_VK1947_Closed");
        f.createWorld(); // Test.vfworld
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        REQUIRE(f.saveSceneCommand("Test.vfScene"));
        f.open(f.scenePath("Test.vfScene"));
        REQUIRE(f.worldService.isWorldMode());
        REQUIRE(f.updateUntil([&] { return f.assigned(rock); }));

        f.dispatcher().execute(we::ClearWorldCommand{});
        REQUIRE(f.saveSceneCommand("Test.vfScene"));
        CHECK(f.savedRoots("Test.vfScene") == Uuids{rock}); // the scene has its entities again
        f.open(f.scenePath("Test.vfScene"));
        CHECK_FALSE(f.worldService.isWorldMode());
        CHECK(f.liveRoots() == Uuids{rock});
    }

    TEST_CASE("VK-1947: only a scene that never named a world opens the one with its name")
    {
        OwnershipFixture f("VertexForge_VK1947_ByName");
        const std::string scene = f.saveFlatScene("Other.vfScene");
        const std::string world = f.writeOtherWorld();

        SUBCASE("the world can be read")
        {
            f.open(scene);
            CHECK(f.worldService.isWorldMode());
        }
        SUBCASE("it cannot")
        {
            overwrite(world, "{");
            f.open(scene);
            CHECK_FALSE(f.worldService.isWorldMode());
            CHECK_FALSE(f.sceneGraph->GetRoot().hasComponent<components::WorldSectorComponent>());
        }
    }

    TEST_CASE("VK-1947: a scene keeps the name of its world while that cannot be read")
    {
        OwnershipFixture f("VertexForge_VK1947_Unreadable");
        f.createWorld();
        const uint64_t rock = f.uuidOf(f.createEntity("Rock", homePosition));
        REQUIRE(f.save());
        const std::string healthy = bytesOf(f.worldPath());

        overwrite(f.worldPath(), "{");
        f.open(f.scenePath());
        REQUIRE_FALSE(f.worldService.isWorldMode());
        REQUIRE(f.save());

        overwrite(f.worldPath(), healthy);
        f.reopen();
        CHECK(f.worldService.isWorldMode());
        CHECK(f.alive(rock));
    }

    // ---- VK-1948 ----

    TEST_CASE("VK-1948: in Edit no entity is alive while its sector is unloaded, so it cannot be put under another one")
    {
        OwnershipFixture f("VertexForge_VK1948_Alive");
        f.createWorld();
        const auto crate = f.createEntity("Crate", homePosition);
        const uint64_t crateUuid = f.uuidOf(crate);
        SUBCASE("static") {}
        SUBCASE("dynamic") { f.setDynamic(crate); }
        const uint64_t cart = f.uuidOf(f.createEntity("Cart", originPosition));
        REQUIRE(f.save());

        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(crateUuid); }));
        REQUIRE(f.save()); // the scene opens without that sector now
        f.reopen(); // the scene file does not bring it back
        CHECK_FALSE(f.alive(crateUuid));

        // With both loaded, one file has it.
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.reparent(f.live(crateUuid), f.live(cart)));
        REQUIRE(f.save());
        CHECK(f.savedUUIDs(home).empty());
        CHECK(f.savedUUIDs(origin) == Uuids{cart});
        CHECK(f.savedEntity(f.sectorFile(origin), cart).at("children").size() == 1);

        f.reopen();
        CHECK(f.liveRoots() == Uuids{cart});
        CHECK(f.alive(crateUuid));
    }

    TEST_CASE("VK-1948: an entity under one that waits for its sector is in the scene file until that has loaded")
    {
        OwnershipFixture f("VertexForge_VK1948_Waiting");
        f.createWorld();
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", homePosition));
        const auto crate = f.createEntity("Crate", originPosition);
        const uint64_t crateUuid = f.uuidOf(crate);
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(stone); }));

        const auto cart = f.createEntity("Cart", homePosition); // its sector's file is not in memory
        const uint64_t cartUuid = f.uuidOf(cart);
        REQUIRE(f.reparent(crate, cart));
        REQUIRE(f.save());
        CHECK(f.savedRoots() == Uuids{cartUuid});
        REQUIRE(f.savedRootEntities().at(0).at("children").size() == 1);
        CHECK(f.savedUUIDs(origin).empty());

        REQUIRE(f.updateUntil([&] { return f.assigned(cartUuid); }));
        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == sorted({stone, cartUuid}));

        f.reopen();
        CHECK(f.liveRoots() == sorted({stone, cartUuid}));
        CHECK(f.alive(crateUuid));
    }
}
