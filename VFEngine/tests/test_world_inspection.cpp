#include <doctest.h>

#include "test_world_inspection_fixture.hpp"

#include "events/vfx/VFXSnapshotEvents.hpp"

#include <fstream>
#include <limits>

// VK-1845: what the MCP world tools read (WorldInspectionEvents.hpp), and the bugs found on the way: a sector was
// Loaded before its entities came, Save World could then replace its file with fewer entities, edits that set no dirty
// flag were lost, a second world in the same folder overwrote the first one's files.

using services::EditorMode;
using services::SectorMembership;
using world::SectorState;
using namespace world_test;

TEST_SUITE("WorldInspection")
{
    // ---- The engine fixes ----

    TEST_CASE("VK-1845: a streamed sector is Loaded only once its entities are there")
    {
        int notifications = 0;
        uint32_t entityCount = 0;
        bool aliveInCallback = false;
        bool worldMatrixInCallback = false;
        uint64_t uuid = 0;
        InspectionFixture f("VertexForge_VK1845_Loaded");
        f.createWorld();
        uuid = f.uuidOf(f.createSaved("Rock", homePosition));

        f.dispatcher().subscribe<we::SectorLoadedNotification>([&](const we::SectorLoadedNotification& loaded)
        {
            if (loaded.gridIndex != 0 || loaded.coord != home)
                return;
            ++notifications;
            entityCount = loaded.entityCount;
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            aliveInCallback = entity != entt::null;
            worldMatrixInCallback = aliveInCallback &&
                f.registry().all_of<components::WorldTransformComponent>(entity);
        });

        f.play();
        REQUIRE_FALSE(f.alive(uuid)); // the sector streams in again
        REQUIRE(f.updateUntil([&] { return f.alive(uuid) && f.stateOf(home) == SectorState::Loaded; }));
        f.updateFrames(5);

        CHECK(notifications == 1);
        CHECK(entityCount == 1);
        CHECK(aliveInCallback);
        CHECK(worldMatrixInCallback); // physics and navigation read it in this callback
    }

    TEST_CASE("VK-1845: Save World while a sector is read keeps what its file holds")
    {
        InspectionFixture f("VertexForge_VK1845_SaveDuringRead");
        f.createWorld();
        const auto old = f.createSaved("Old", homePosition);
        const uint64_t oldUuid = f.uuidOf(old);
        f.reopenWorld({old});
        f.setEditModeStreaming();

        const uint64_t added = f.uuidOf(f.createEntity("New", homePosition));
        f.updateFrames(1); // the streamer starts the read; the result is taken in the next frame at the earliest
        REQUIRE(f.stateOf(home) == SectorState::Loading);
        CHECK_FALSE(f.assigned(added));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home) == Uuids{oldUuid});

        REQUIRE(f.updateUntil([&] { return f.alive(oldUuid) && f.assigned(added); }));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home) == sorted({oldUuid, added}));
    }

    TEST_CASE("VK-1845: an entity moved to another grid is saved there")
    {
        InspectionFixture f("VertexForge_VK1845_Grid");
        f.createWorld();
        we::AddWorldGridCommand grid;
        grid.name = "Clutter";
        grid.sectorConfig.sectorWorldSize = 50.0f;
        REQUIRE(f.dispatcher().execute(grid) == 1);
        const world::SectorCoord clutter(5, 3); // 250 / 50, 150 / 50

        const auto entity = f.createEntity("Bush", homePosition);
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        f.checkOnlyIn(uuid, home);

        events::scene::SetEntityStreamingGridCommand toClutter;
        toClutter.entity = entity;
        toClutter.gridIndex = 1;
        REQUIRE(f.dispatcher().execute(toClutter));
        f.updateFrames(1);
        CHECK(f.listings(uuid).empty()); // of the primary grid
        const auto info = f.sectorOf(entity);
        CHECK(info.membership == SectorMembership::Sector);
        CHECK(info.gridIndex == 1);
        CHECK(info.coord == clutter);
        CHECK(f.contents(clutter, 1).summary.state == SectorState::Loaded);

        REQUIRE(f.worldService.saveWorld({}));
        const std::string file = f.contents(clutter, 1).filePath;
        CHECK(f.savedEntity(file, uuid).at("transform").at("position").at(0).get<float>() == doctest::Approx(250.0f));

        f.moveTo(entity, glm::vec3(260.0f, 0.0f, 150.0f)); // the same 50 m sector
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedEntity(file, uuid).at("transform").at("position").at(0).get<float>() == doctest::Approx(260.0f));
    }

    TEST_CASE("VK-1845: a nested entity gets no sector of its own from its streaming policy")
    {
        InspectionFixture f("VertexForge_VK1845_Nested");
        f.createWorld();
        const auto parent = f.createEntity("Parent", homePosition);
        const auto child = f.createEntity("Child", glm::vec3(1.0f, 0.0f, 0.0f), parent);
        f.updateFrames(1);

        f.setSpatiallyLoaded(child, false);
        f.updateFrames(1);
        f.setSpatiallyLoaded(child, true);
        f.updateFrames(1);

        CHECK(f.listings(f.uuidOf(child)).empty()); // it is saved inside its parent
        f.checkOnlyIn(f.uuidOf(parent), home);
    }

    TEST_CASE("VK-1845: an entity that becomes a camera or a UI canvas leaves its sector")
    {
        InspectionFixture f("VertexForge_VK1845_Camera");
        f.createWorld();
        const auto entity = f.createEntity("Eye", homePosition);
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        f.checkOnlyIn(uuid, home);

        SUBCASE("camera") { f.registry().emplace<components::CameraComponent>(f.raw(entity)); }
        SUBCASE("UI canvas") { f.registry().emplace<components::UICanvasComponent>(f.raw(entity)); }
        CHECK(f.sectorOf(entity).membership == SectorMembership::NotStreamed);

        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.listings(uuid).empty());
        CHECK_FALSE(f.assigned(uuid));
        CHECK(f.savedUUIDs(home).empty());

        // The game would lose its view or its HUD with the sector.
        f.play();
        f.updateFrames(5);
        CHECK(f.alive(uuid));
    }

    TEST_CASE("VK-1845: loading a sector that is loaded changes nothing")
    {
        InspectionFixture f("VertexForge_VK1845_LoadTwice");
        f.createWorld();
        const uint64_t old = f.uuidOf(f.createSaved("Old", homePosition));
        const uint64_t added = f.uuidOf(f.createEntity("New", homePosition));
        f.updateFrames(1);
        REQUIRE(f.dirty(home));

        CHECK(f.worldService.loadSector(0, home));
        f.updateFrames(3);
        CHECK(f.stateOf(home) == SectorState::Loaded);
        CHECK(f.dirty(home));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home) == sorted({old, added}));
    }

    TEST_CASE("VK-1845: a sector file that cannot be read is given up, and the others still load")
    {
        const LoggedErrors errors;
        InspectionFixture f("VertexForge_VK1845_Broken");
        f.createWorld();
        const uint64_t lost = f.uuidOf(f.createSaved("Lost", originPosition));
        const uint64_t good = f.uuidOf(f.createSaved("Good", homePosition));
        const std::string brokenFile = f.sectorFile(origin);
        const std::string healthy = bytesOf(brokenFile);
        overwrite(brokenFile, "broken");

        // The broken one is the nearest, and one sector is loaded per frame: it used to be tried forever.
        f.play();
        REQUIRE(f.settle());
        f.updateFrames(50);
        CHECK(f.alive(good));
        CHECK_FALSE(f.alive(lost));
        CHECK(f.stateOf(origin) == SectorState::Unloaded);
        CHECK(errors.count("Async sector load failed for (0,0)") == 3);

        const auto status = f.streaming();
        CHECK(status.settled);
        REQUIRE(status.failedSectors.size() == 1);
        CHECK(status.failedSectors[0].first == 0);
        CHECK(status.failedSectors[0].second == origin);
        CHECK(f.contents(origin).summary.loadFailed);
        CHECK_FALSE(f.contents(home).summary.loadFailed);

        // Asked for by name, the repaired file is read again.
        overwrite(brokenFile, healthy);
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.alive(lost));
        CHECK(f.streaming().failedSectors.empty());
    }

    TEST_CASE("VK-1845: a folder holds one world")
    {
        InspectionFixture f("VertexForge_VK1845_Folder");
        f.createWorld();
        f.createSaved("Rock", homePosition);
        const std::string file = f.sectorFile(home);
        const std::string before = bytesOf(file);
        REQUIRE_FALSE(before.empty());
        world::SectorConfig sectors;
        sectors.sectorWorldSize = 50.0f;
        const fs::path second = f.project / "B.vfworld";
        const auto createSecond = [&]
        { return f.worldService.createWorld("B", second.string(), sectors, world::SectorStreamingConfig{}); };

        SUBCASE("the first world is open and stays open")
        {
            CHECK_FALSE(createSecond());
            CHECK(f.worldService.isWorldMode());
            CHECK(f.fileStatus().name == "Test");
        }
        SUBCASE("no world is open")
        {
            f.worldService.clearWorld();
            CHECK_FALSE(createSecond());
            CHECK_FALSE(f.worldService.isWorldMode());
        }
        SUBCASE("only the sector files are left")
        {
            f.worldService.clearWorld();
            REQUIRE(fs::remove(f.worldPath()));
            CHECK_FALSE(createSecond());
            CHECK_FALSE(f.worldService.isWorldMode());
        }
        CHECK_FALSE(fs::exists(second));
        CHECK(bytesOf(file) == before);
    }

    TEST_CASE("VK-1845: another world in the folder is found whatever the case of its extension")
    {
        InspectionFixture f("VertexForge_VK1845_FolderCase");
        f.createWorld();
        f.createSaved("Rock", homePosition);
        world::SectorConfig target;
        target.sectorWorldSize = 50.0f;
        REQUIRE(f.worldService.previewRepartition(0, target).refusal.empty());

        // The world's own file under another spelling is no other world.
        REQUIRE(f.worldService.loadWorld((f.project / "TEST.VFWORLD").string()));
        CHECK(f.worldService.previewRepartition(0, target).refusal.empty());

        overwrite(f.project / "B.VFWORLD", "{}");
        CHECK(f.worldService.previewRepartition(0, target).refusal.find("B.VFWORLD") != std::string::npos);
        CHECK_FALSE(f.worldService.convertWorldToFlat());
        CHECK(f.worldService.isWorldMode());
    }

    TEST_CASE("VK-1845: converting a world to a flat scene does everything or nothing")
    {
        InspectionFixture f("VertexForge_VK1845_Flatten");
        f.createWorld();
        we::AddWorldGridCommand grid;
        grid.name = "Clutter";
        grid.sectorConfig.sectorWorldSize = 50.0f;
        REQUIRE(f.dispatcher().execute(grid) == 1);
        const auto rock = f.createEntity("Rock", homePosition);
        const auto bush = f.createEntity("Bush", glm::vec3(25.0f, 0.0f, 25.0f));
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t bushUuid = f.uuidOf(bush);
        events::scene::SetEntityStreamingGridCommand toClutter;
        toClutter.entity = bush;
        toClutter.gridIndex = 1;
        REQUIRE(f.dispatcher().execute(toClutter));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({rock, bush});

        const fs::path rockFile = f.sectorFile(home);
        const fs::path bushFile = f.contents(origin, 1).filePath; // read after the first grid's
        const fs::path backup = f.project / "sectors.bak";
        const auto checkUntouched = [&]
        {
            f.updateFrames(5); // a queued spawn would run now
            CHECK(f.worldService.isWorldMode());
            CHECK_FALSE(f.alive(rockUuid));
            CHECK_FALSE(f.alive(bushUuid));
            CHECK(fs::exists(f.worldPath()));
            CHECK(fs::exists(rockFile));
            CHECK(fs::exists(bushFile));
        };

        SUBCASE("a file cannot be read")
        {
            overwrite(bushFile, "broken");
            CHECK_FALSE(f.worldService.convertWorldToFlat());
            checkUntouched();
            CHECK_FALSE(fs::exists(backup));
        }
        SUBCASE("a file cannot be moved")
        {
            std::ifstream reader(bushFile, std::ios::binary); // shares reading, not renaming
            REQUIRE(reader.is_open());
            CHECK_FALSE(f.worldService.convertWorldToFlat());
            checkUntouched();
        }
        SUBCASE("nothing is in the way")
        {
            REQUIRE(f.worldService.convertWorldToFlat());
            CHECK_FALSE(f.worldService.isWorldMode());
            CHECK(f.alive(rockUuid));
            CHECK(f.alive(bushUuid));
            CHECK_FALSE(fs::exists(f.worldPath()));
            CHECK_FALSE(fs::exists(rockFile));
            CHECK_FALSE(fs::exists(bushFile));
            CHECK(fs::exists(backup / "Test.vfworld"));
            CHECK(fs::exists(backup / rockFile.filename()));
            CHECK(fs::exists(backup / bushFile.filename()));
        }
    }

    TEST_CASE("VK-1845: creating a world announces it, and so does closing it")
    {
        std::vector<std::string> loaded;
        std::vector<std::string> closed;
        InspectionFixture f("VertexForge_VK1845_Announced");
        f.dispatcher().subscribe<we::WorldLoadedNotification>(
            [&](const we::WorldLoadedNotification& world) { loaded.push_back(world.worldPath); });
        f.dispatcher().subscribe<we::WorldClosedNotification>(
            [&](const we::WorldClosedNotification& world) { closed.push_back(world.worldPath); });

        f.createWorld();
        CHECK(loaded.size() == 1);
        CHECK(closed.empty());
        const std::string path = f.fileStatus().filePath;

        f.worldService.clearWorld();
        f.worldService.clearWorld(); // no world is open any more
        CHECK(loaded == std::vector<std::string>{path});
        CHECK(closed == std::vector<std::string>{path});
    }

    TEST_CASE("VK-1845: the VFX state of a streamed entity survives until it is taken")
    {
        InspectionFixture f("VertexForge_VK1845_VFX");
        namespace vs = events::vfx::snapshot;
        f.dispatcher().registerQueryHandler<vs::CaptureVFXSnapshotQuery>(
            [](const vs::CaptureVFXSnapshotQuery& query) -> std::optional<vs::VFXPlaybackSnapshot>
            {
                if (query.instanceId != 7)
                    return std::nullopt;
                vs::VFXPlaybackSnapshot snapshot;
                snapshot.emissionTime = 3.0f;
                return snapshot;
            });

        f.createWorld();
        const auto fire = f.createEntity("Fire", homePosition);
        const uint64_t uuid = f.uuidOf(fire);
        f.registry().emplace<components::VFXComponent>(f.raw(fire));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.play();
        REQUIRE(f.updateUntil([&] { return f.alive(uuid) && f.stateOf(home) == SectorState::Loaded; }));

        we::SetStreamingPausedCommand pause; // the sector moves only when this test says so
        pause.paused = true;
        f.dispatcher().execute(pause);
        f.registry().emplace_or_replace<components::VFXComponent>(scene::EntityRegistry::findByUUID(uuid))
            .runtimeInstanceId = 7;
        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(uuid); }));
        REQUIRE(f.loadAndWait(home));
        f.updateFrames(1); // the VFX task runs in a later frame than the sector stage

        vs::GetVFXSnapshotQuery take;
        take.entityUUID = uuid;
        const auto snapshot = f.dispatcher().query(take);
        REQUIRE(snapshot.has_value());
        CHECK(snapshot->emissionTime == 3.0f);
        CHECK_FALSE(f.dispatcher().query(take).has_value());
    }

    TEST_CASE("VK-1845: unloading an edited sector by hand gives its edits up")
    {
        InspectionFixture f("VertexForge_VK1845_Discard");
        f.createWorld();
        const auto old = f.createSaved("Old", homePosition);
        const uint64_t oldUuid = f.uuidOf(old);
        f.moveTo(old, glm::vec3(260.0f, 0.0f, 150.0f));
        const uint64_t added = f.uuidOf(f.createEntity("New", homePosition));
        f.updateFrames(1);
        CHECK(f.fileStatus().dirtySectors[0] == Coords{home});
        CHECK(f.fileStatus().unsavedEntities == 1);

        REQUIRE(f.worldService.unloadSector(0, home));
        CHECK(f.fileStatus().dirtySectors[0].empty());
        CHECK(f.fileStatus().unsavedEntities == 0);
        REQUIRE(f.updateUntil([&] { return !f.alive(oldUuid) && !f.alive(added); }));

        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home) == Uuids{oldUuid});
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.alive(oldUuid));
        CHECK(f.positionX(oldUuid) == 250.0f);
        CHECK_FALSE(f.alive(added));
        CHECK_FALSE(f.dirty(home));
    }

    TEST_CASE("VK-1845: a sector that gave up its only entities gets no file")
    {
        InspectionFixture f("VertexForge_VK1845_NoEmptyFile");
        f.createWorld();
        const uint64_t added = f.uuidOf(f.createEntity("New", homePosition));
        f.updateFrames(1);
        f.checkOnlyIn(added, home);
        const fs::path file = f.project / "sectors" / world::sectorFileName(0, home);

        SUBCASE("unloaded by hand")
        {
            REQUIRE(f.worldService.unloadSector(0, home));
            REQUIRE(f.updateUntil([&] { return !f.alive(added); }));
            REQUIRE(f.worldService.saveWorld({}));
            const auto* sector = f.worldService.getSectorManager().getSector(home);
            REQUIRE(sector != nullptr);
            CHECK(sector->filePath.empty());
            CHECK_FALSE(fs::exists(file));
        }
        SUBCASE("still in memory")
        {
            REQUIRE(f.worldService.saveWorld({}));
            CHECK(f.savedUUIDs(home) == Uuids{added});
            CHECK(fs::exists(file));
        }
    }

    TEST_CASE("VK-1845: an unsaved dynamic entity is still saved after its sector went and came back")
    {
        InspectionFixture f("VertexForge_VK1845_Dynamic");
        f.createWorld();
        const uint64_t old = f.uuidOf(f.createSaved("Old", homePosition));
        const auto cart = f.createEntity("Cart", homePosition);
        const uint64_t cartUuid = f.uuidOf(cart);
        f.registry().get<components::TransformComponent>(f.raw(cart)).isStatic = false;
        f.updateFrames(1);

        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(old); }));
        REQUIRE(f.alive(cartUuid)); // dynamic entities outlive their sector
        CHECK(f.fileStatus().unsavedEntities == 1);

        REQUIRE(f.loadAndWait(home));
        f.checkOnlyIn(cartUuid, home);
        CHECK(f.dirty(home));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home) == sorted({old, cartUuid}));
    }

    TEST_CASE("VK-1845: an entity put under another one is saved inside it, and joins a sector when it comes back")
    {
        InspectionFixture f("VertexForge_VK1845_Reparent");
        f.createWorld();
        const auto cart = f.createEntity("Cart", originPosition);
        const auto crate = f.createEntity("Crate", homePosition);
        const uint64_t cartUuid = f.uuidOf(cart);
        const uint64_t crateUuid = f.uuidOf(crate);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));

        REQUIRE(f.reparent(crate, cart));
        CHECK(f.listings(crateUuid).empty());
        CHECK(f.sectorOf(crate).root == cart);
        CHECK(f.sectorOf(crate).coord == origin);
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(home).empty());
        CHECK(f.savedUUIDs(origin) == Uuids{cartUuid});
        const auto savedCart = f.savedEntity(f.sectorFile(origin), cartUuid);
        REQUIRE(savedCart.at("children").size() == 1);
        CHECK(savedCart.at("children").at(0).at("uuid").get<uint64_t>() == crateUuid);

        REQUIRE(f.reparent(crate, services::internal::toHandle(f.sceneGraph->GetRoot().getHandle())));
        f.updateFrames(1);
        const auto back = f.sectorOf(crate);
        REQUIRE(back.membership == SectorMembership::Sector);
        f.checkOnlyIn(crateUuid, back.coord);
        REQUIRE(f.worldService.saveWorld({}));
        const Uuids saved = f.savedUUIDs(back.coord);
        CHECK(std::find(saved.begin(), saved.end(), crateUuid) != saved.end());
        const auto alone = f.savedEntity(f.sectorFile(origin), cartUuid);
        CHECK((!alone.contains("children") || alone.at("children").empty()));
    }

    TEST_CASE("VK-1845: a sector that could not be written stays unsaved")
    {
        InspectionFixture f("VertexForge_VK1845_WriteFails");
        f.createWorld();
        f.createSaved("Written", originPosition);
        // A folder in the file's place: nothing can replace it.
        const fs::path blocked = f.project / "sectors" / world::sectorFileName(0, home);
        fs::create_directories(blocked / "in the way");

        const uint64_t uuid = f.uuidOf(f.createEntity("Rock", homePosition));
        f.updateFrames(1);
        CHECK_FALSE(f.worldService.saveWorld({}));
        CHECK(f.fileStatus().dirtySectors[0] == Coords{home});
        CHECK(f.fileStatus().unsavedEntities == 1);

        fs::remove_all(blocked);
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.fileStatus().dirtySectors[0].empty());
        CHECK(f.fileStatus().unsavedEntities == 0);
        CHECK(f.savedUUIDs(home) == Uuids{uuid});
    }

    // ---- What the tools read ----

    TEST_CASE("VK-1845: where an entity streams")
    {
        InspectionFixture f("VertexForge_VK1845_Membership");
        const auto early = f.createEntity("Early", homePosition);
        CHECK(f.sectorOf(early).membership == SectorMembership::Unassigned); // no world is open
        f.createWorld();

        const auto parent = f.createEntity("Parent", homePosition);
        const auto child = f.createEntity("Child", glm::vec3(1.0f, 0.0f, 0.0f), parent);
        CHECK(f.sectorOf(parent).membership == SectorMembership::Waiting);
        CHECK(f.sectorOf(child).membership == SectorMembership::Waiting);
        CHECK(f.fileStatus().waitingEntities >= 1);
        CHECK_FALSE(f.streaming().settled);

        f.updateFrames(1);
        for (const auto entity : {parent, child})
        {
            const auto info = f.sectorOf(entity);
            CHECK(info.membership == SectorMembership::Sector);
            CHECK(info.gridIndex == 0);
            CHECK(info.coord == home);
            CHECK(info.root == parent);
            CHECK(info.uuid == f.uuidOf(entity));
        }
        CHECK(f.fileStatus().waitingEntities == 0);
        CHECK(f.fileStatus().unsavedEntities == 1); // the parent: its file holds the child

        const auto pinned = f.createEntity("Pinned", homePosition);
        f.setSpatiallyLoaded(pinned, false);
        f.updateFrames(1);
        CHECK(f.sectorOf(pinned).membership == SectorMembership::AlwaysLoaded);
        CHECK(f.sectorOf(services::internal::toHandle(f.sceneGraph->GetRoot().getHandle())).membership ==
              SectorMembership::NotStreamed);
        CHECK(f.sectorOf(services::EntityHandle::invalid()).membership == SectorMembership::Unassigned);
    }

    TEST_CASE("VK-1845: what a sector holds")
    {
        InspectionFixture f("VertexForge_VK1845_Contents");
        f.createWorld();
        const auto rock = f.createSaved("Rock", homePosition);
        const uint64_t uuid = f.uuidOf(rock);

        const auto loaded = f.contents(home);
        CHECK(loaded.exists);
        CHECK(loaded.filePath == f.sectorFile(home));
        CHECK(loaded.summary.coord == home);
        CHECK(loaded.summary.ready);
        CHECK(loaded.summary.hasFile);
        CHECK_FALSE(loaded.summary.dirty);
        CHECK(loaded.summary.entityCount == 1);
        REQUIRE(loaded.entities.size() == 1);
        CHECK(loaded.entities[0].entity == rock);
        CHECK(loaded.entities[0].uuid == uuid);
        CHECK(loaded.entities[0].name == "Rock");
        CHECK(loaded.entities[0].isStatic);

        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.updateUntil([&] { return !f.alive(uuid); }));
        const auto unloaded = f.contents(home);
        CHECK(unloaded.exists);
        CHECK(unloaded.entities.empty());
        CHECK_FALSE(unloaded.summary.ready);
        CHECK(unloaded.summary.state == SectorState::Unloaded);
        CHECK(unloaded.summary.entityCount == 1); // from the file's header

        CHECK_FALSE(f.contents(world::SectorCoord(9, 9)).exists);
        CHECK_FALSE(f.contents(home, 3).exists); // no such grid, and not the primary grid's sector
        we::GetWorldSectorsQuery sectors;
        CHECK(f.dispatcher().query(sectors).size() == 1);
        sectors.gridIndex = 3;
        CHECK(f.dispatcher().query(sectors).empty());
    }

    TEST_CASE("VK-1845: Play streams around the test centre")
    {
        InspectionFixture f("VertexForge_VK1845_Centre");
        f.createWorld();
        const uint64_t uuid = f.uuidOf(f.createSaved("Rock", homePosition));
        f.play();
        REQUIRE(f.settle());
        CHECK(f.alive(uuid)); // the camera is at the origin
        CHECK(f.streaming().streamingActive);
        CHECK_FALSE(f.streaming().testCentre);

        const glm::vec3 away(2000.0f, 0.0f, 2000.0f);
        REQUIRE(f.setCentre(away));
        const auto status = f.streaming(); // before any frame
        CHECK_FALSE(status.settled);
        CHECK(status.testCentre);
        CHECK(status.centre == away);
        REQUIRE(f.settle());
        CHECK_FALSE(f.alive(uuid));
        CHECK(f.stateOf(home) == SectorState::Unloaded);

        REQUIRE(f.setCentre(std::nullopt));
        CHECK_FALSE(f.streaming().settled);
        REQUIRE(f.settle());
        CHECK(f.alive(uuid));
        CHECK(f.stateOf(home) == SectorState::Loaded);
    }

    TEST_CASE("VK-1845: settled means that every far sector has gone")
    {
        InspectionFixture f("VertexForge_VK1845_Settled");
        f.createWorld();
        Uuids uuids;
        for (int x = -2; x < 2; ++x)
        {
            for (int z = -1; z < 2; ++z)
            {
                uuids.push_back(f.uuidOf(f.createEntity(
                    "Rock", glm::vec3(static_cast<float>(x) * 100.0f + 50.0f, 0.0f,
                                      static_cast<float>(z) * 100.0f + 50.0f))));
            }
        }
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.play();
        REQUIRE(f.settle());
        REQUIRE(f.streaming().loadedSectors == 12);

        // One sector leaves per frame, and between two of them nothing is pending.
        REQUIRE(f.setCentre(glm::vec3(5000.0f, 0.0f, 5000.0f)));
        REQUIRE(f.settle());
        const auto status = f.streaming();
        CHECK(status.loadedSectors == 0);
        CHECK(status.heldActions == 0);
        for (const uint64_t uuid : uuids)
            CHECK_FALSE(f.alive(uuid));
    }

    TEST_CASE("VK-1845: the test centre is for one session")
    {
        InspectionFixture f("VertexForge_VK1845_CentreReset");
        CHECK_FALSE(f.setCentre(glm::vec3(0.0f))); // no world is open
        f.createWorld();
        CHECK_FALSE(f.setCentre(glm::vec3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f)));
        CHECK_FALSE(f.setCentre(glm::vec3(1.0e9f, 0.0f, 0.0f)));
        CHECK_FALSE(f.streaming().testCentre);
        REQUIRE(f.setCentre(homePosition));
        REQUIRE(f.streaming().testCentre);

        SUBCASE("Play") { f.play(); }
        SUBCASE("Stop")
        {
            f.play();
            REQUIRE(f.setCentre(homePosition));
            f.stop();
        }
        SUBCASE("the world is closed")
        {
            f.worldService.clearWorld();
            CHECK_FALSE(f.streaming().testCentre);
            REQUIRE(f.worldService.loadWorld(f.worldPath()));
        }
        SUBCASE("the world is opened again") { REQUIRE(f.worldService.loadWorld(f.worldPath())); }
        SUBCASE("a new scene") { f.switchScene(f.worldPath()); }
        CHECK(f.streaming().worldMode);
        CHECK_FALSE(f.streaming().testCentre);
    }

    // ---- Edits that set no dirty flag ----

    TEST_CASE("VK-1845: a component edit is noticed, saved and read back")
    {
        InspectionFixture f("VertexForge_VK1845_Content");
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp);
        f.registry().emplace<components::MeshComponent>(f.raw(lamp));
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.registry().emplace<components::ColliderComponent>(f.raw(lamp));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));

        f.updateFrames(100);
        CHECK(f.fileStatus(true).dirtySectors[0].empty()); // nothing was edited

        f.setIntensity(lamp, 5.0f);
        CHECK(f.fileStatus(false).dirtySectors[0].empty()); // cheap, and blind to this edit
        CHECK(f.fileStatus(true).dirtySectors[0] == Coords{home});
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.fileStatus(true).dirtySectors[0].empty());

        f.reopenWorld({lamp});
        REQUIRE(f.loadAndWait(home));
        CHECK(f.intensityOf(uuid) == 5.0f);
        f.updateFrames(10);
        CHECK(f.fileStatus(true).dirtySectors[0].empty()); // loading edits nothing
    }

    TEST_CASE("VK-1845: Play keeps a component edit that was not saved")
    {
        InspectionFixture f("VertexForge_VK1845_PlayEdit");
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        const uint64_t clean = f.uuidOf(f.createEntity("Clean", originPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.setIntensity(lamp, 5.0f);

        f.play();
        CHECK_FALSE(f.alive(clean)); // read from its file again
        REQUIRE(f.alive(uuid));
        CHECK(f.intensityOf(uuid) == 5.0f);
        f.updateFrames(20);
        REQUIRE(f.alive(uuid));
        CHECK(f.intensityOf(uuid) == 5.0f);
    }

    TEST_CASE("VK-1845: an edit-mode streamer does not unload an edited sector")
    {
        InspectionFixture f("VertexForge_VK1845_StreamedEdit");
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        const uint64_t clean = f.uuidOf(f.createEntity("Clean", originPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.setEditModeStreaming();
        f.setIntensity(lamp, 5.0f);

        REQUIRE(f.setCentre(glm::vec3(5000.0f, 0.0f, 5000.0f)));
        REQUIRE(f.updateUntil([&] { return !f.alive(clean); }));
        REQUIRE(f.settle());
        REQUIRE(f.alive(uuid));
        CHECK(f.intensityOf(uuid) == 5.0f);
        CHECK(f.dirty(home));
    }

    TEST_CASE("VK-1845: the selected entity's sector stays, and holds up no other unload")
    {
        InspectionFixture f("VertexForge_VK1845_Selected");
        f.createWorld(); // one unload per frame
        const auto selected = f.createEntity("Selected", originPosition); // the farthest from the centre below
        const uint64_t selectedUuid = f.uuidOf(selected);
        const uint64_t other = f.uuidOf(f.createEntity("Other", homePosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        events::scene::SelectEntityCommand select;
        select.entity = selected;
        f.dispatcher().execute(select);

        f.setEditModeStreaming();
        REQUIRE(f.setCentre(glm::vec3(5000.0f, 0.0f, 5000.0f)));
        REQUIRE(f.updateUntil([&] { return !f.alive(other); }));
        REQUIRE(f.settle());
        CHECK(f.alive(selectedUuid));
        CHECK(f.streaming().heldActions == 1);
        CHECK_FALSE(f.dirty(origin)); // held, not edited

        select.entity.reset();
        f.dispatcher().execute(select);
        CHECK(f.updateUntil([&] { return !f.alive(selectedUuid); }));
    }

    TEST_CASE("VK-1845: an entity that was alive before its sector loaded is compared with the file")
    {
        InspectionFixture f("VertexForge_VK1845_Adopted");
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({}); // the entity stays alive

        bool edited = false;
        SUBCASE("it is what the file holds") {}
        SUBCASE("it was edited meanwhile")
        {
            edited = true;
            f.setIntensity(lamp, 5.0f);
        }
        REQUIRE(f.loadAndWait(home));
        CHECK_FALSE(f.dirty(home)); // loading edits nothing
        CHECK(f.fileStatus(true).dirtySectors[0] == (edited ? Coords{home} : Coords{}));
    }

    TEST_CASE("VK-1845: the position the engine gives an entity on a socket is no edit")
    {
        InspectionFixture f("VertexForge_VK1845_Socket");
        const auto hand = f.createEntity("Hand", homePosition);
        const auto sword = f.createEntity("Sword", glm::vec3(1.0f, 2.0f, 3.0f), hand);
        auto& attachment = f.registry().emplace<components::SocketAttachmentComponent>(f.raw(sword));
        attachment.parentEntity = f.raw(hand);
        attachment.parentEntityName = "Hand";
        attachment.socketName = "Grip";
        attachment.cachedSocketIndex = 0;

        using Serialization = world::WorldSectorSerialization;
        const auto saved = Serialization::entityContentHash(f.raw(hand));
        REQUIRE(saved.has_value());
        CHECK_FALSE(Serialization::entityContentDiffers(f.raw(hand), *saved));

        auto& transform = f.registry().get<components::TransformComponent>(f.raw(sword));
        SUBCASE("the engine placed it")
        {
            transform.position.x = 9.0f;
            CHECK_FALSE(Serialization::entityContentDiffers(f.raw(hand), *saved));
        }
        SUBCASE("its rotation is an offset the user gave")
        {
            transform.rotation.y = 45.0f;
            CHECK(Serialization::entityContentDiffers(f.raw(hand), *saved));
        }
        SUBCASE("the socket was not found, so the user placed it")
        {
            f.registry().get<components::SocketAttachmentComponent>(f.raw(sword)).cachedSocketIndex = -1;
            transform.position.x = 9.0f;
            CHECK(Serialization::entityContentDiffers(f.raw(hand), *saved));
        }
        SUBCASE("the entity that carries it moved")
        {
            f.registry().get<components::TransformComponent>(f.raw(hand)).position.x = 260.0f;
            CHECK(Serialization::entityContentDiffers(f.raw(hand), *saved));
        }
    }

    TEST_CASE("VK-1845: what Save World would do now")
    {
        InspectionFixture f("VertexForge_VK1845_FileStatus");
        CHECK_FALSE(f.fileStatus().worldMode);
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp); // now: Play destroys this entity and reads it from the file again
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        auto status = f.fileStatus();
        CHECK(status.worldMode);
        CHECK(status.name == "Test");
        CHECK(status.saveRefusal.empty());
        CHECK_FALSE(status.settingsEdited);

        we::SetStreamingConfigCommand streaming;
        streaming.config = f.dispatcher().query(we::GetPersistedStreamingConfigQuery{});
        streaming.config.loadRadius = 3.0f;
        f.dispatcher().execute(streaming);
        CHECK(f.fileStatus().settingsEdited);

        f.play();
        CHECK(f.fileStatus().settingsEdited); // the edited world's, which comes back after Stop
        status = f.fileStatus(true);
        REQUIRE_FALSE(status.saveRefusal.empty());
        CHECK(status.saveRefusal.back() != '.'); // the tools print it inside a sentence
        CHECK_FALSE(f.worldService.saveWorld({}));

        // Gameplay changes components too. Marked as an edit, they would keep the sector loaded for the session.
        REQUIRE(f.updateUntil([&] { return f.alive(uuid) && f.stateOf(home) == SectorState::Loaded; }));
        f.setIntensity(services::internal::toHandle(scene::EntityRegistry::findByUUID(uuid)), 9.0f);
        CHECK(f.fileStatus(true).dirtySectors[0].empty());
        CHECK_FALSE(f.dirty(home));

        f.stop();
        CHECK_FALSE(f.fileStatus().saveRefusal.empty()); // the scene from before Play is not back yet
        CHECK_FALSE(f.worldService.saveWorld({}));
    }
}
