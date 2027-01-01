#include <doctest.h>

#include "test_world_inspection_fixture.hpp"
#include "test_hlod_mesh_helper.hpp" // after Components.hpp: it brings in windows.h

#include "asset/AssetGUID.hpp"
#include "asset/AssetRef.hpp"
#include "events/render/HLODMeshEvents.hpp"
#include "events/scene/PluginComponentEvents.hpp"
#include "events/world/HLODEvents.hpp"
#include "resource/ResourceLoadScheduler.hpp"
#include "serialization/SerializationFileAccess.hpp"
#include "undo/EntityIdRemap.hpp"
#include "undo/McpUndoCommands.hpp"
#include "world/HLODSerialization.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// VK-1845: what the sector files hold against what is alive (WorldSectorSavedStateOps.cpp). No entity that a file has
// may get lost: not by an unload before the next save, not by a sector that could be read only in part.
// test_scene_world_ownership.cpp has what goes to the scene file.

using world::SectorState;
using namespace world_test;

namespace
{
    struct SavedStateFixture : InspectionFixture
    {
        using InspectionFixture::InspectionFixture;

        // Rewrites a sector's file as another editor, another machine or a broken plugin would have left it.
        void rewriteFile(const world::SectorCoord& coord, const std::function<void(nlohmann::json& entity)>& change)
        {
            const std::string file = sectorFile(coord);
            std::vector<nlohmann::json> entities;
            REQUIRE(world::WorldSectorSerialization::loadSector(file, entities));
            for (auto& entity : entities)
                change(entity);
            REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(coord, entities, {}, file));
        }

        services::EntityHandle live(uint64_t uuid)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            return services::internal::toHandle(entity);
        }

        bool isLoaded(const world::SectorCoord& coord) { return stateOf(coord) == SectorState::Loaded; }

        bool unloadAndWait(const world::SectorCoord& coord, uint64_t uuid)
        {
            return worldService.unloadSector(0, coord) && updateUntil([&] { return !alive(uuid); });
        }

        // As after a load of an old scene: Cart, saved in (0,0), and Crate, saved in (2,1), are alive, no sector is loaded,
        // and both wait for theirs.
        std::pair<uint64_t, uint64_t> openSceneWithCartAndCrate()
        {
            createWorld();
            const uint64_t cart = uuidOf(createSaved("Cart", originPosition));
            const uint64_t crate = uuidOf(createSaved("Crate", homePosition));
            reopenWorld({});
            return {cart, crate};
        }

        std::size_t savedChildren(const world::SectorCoord& coord, uint64_t uuid)
        {
            const nlohmann::json entity = savedEntity(sectorFile(coord), uuid);
            return entity.contains("children") ? entity.at("children").size() : 0;
        }

        // Play streams around it.
        static void lookFrom(const glm::vec3& position)
        {
            events::render::CameraPositionUpdatedNotification camera;
            camera.position = position;
            dispatcher().publish(camera);
        }

        bool repartition(float sectorSize)
        {
            world::SectorConfig target;
            target.sectorWorldSize = sectorSize;
            world::RepartitionSummary summary;
            const bool applied = worldService.applyRepartition(0, target, &summary);
            CHECK(summary.refusal == "");
            return applied;
        }
    };

    // No read starts while it lives.
    struct HeldReads
    {
        HeldReads()
        {
            resource::ResourceSchedulerConfig config;
            config.maxConcurrentLoads = 0;
            resource::ResourceLoadScheduler::instance().init(config);
        }
        ~HeldReads()
        {
            resource::ResourceLoadScheduler::instance().init({});
            resource::ResourceLoadScheduler::instance().update(glm::vec3(0.0f)); // drops the cancelled ones
        }
        HeldReads(const HeldReads&) = delete;
        HeldReads& operator=(const HeldReads&) = delete;
    };

    bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }
}

TEST_SUITE("WorldSavedState")
{
    // ---- Unloading by hand ----

    TEST_CASE("VK-1845: a sector is not unloaded while that would lose an entity that a file has")
    {
        const LoggedErrors errors;
        SavedStateFixture f("VertexForge_VK1845_UnloadMoved");
        f.createWorld();
        const auto rock = f.createSaved("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t stone = f.uuidOf(f.createSaved("Stone", homePosition));
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
        CHECK(f.unloadCheck(home).refusal.empty());

        f.moveTo(rock, homePosition);
        f.updateFrames(1);
        f.checkOnlyIn(rockUuid, home);

        SUBCASE("asked for at once") {}
        SUBCASE("after Play")
        {
            f.play();
            f.stop();
            f.switchScene(f.worldPath()); // the restore; both sectors were edited, so their entities are alive
            f.checkOnlyIn(rockUuid, home);
        }

        const auto movedIn = f.unloadCheck(home);
        CHECK(movedIn.unsavedEdits);
        CHECK(contains(movedIn.refusal, "'Rock' came here from sector (0,0)"));
        CHECK(contains(movedIn.refusal, "Save World"));
        CHECK(movedIn.refusal.back() != '.'); // the tools print it inside a sentence
        CHECK(contains(f.unloadCheck(origin).refusal, "'Rock' left this sector"));

        CHECK_FALSE(f.worldService.unloadSector(0, home));
        CHECK_FALSE(f.worldService.unloadSector(0, origin));
        CHECK(errors.count("Cannot unload sector (2,1) on grid 0: entity 'Rock' came here from sector (0,0)") == 1);
        f.updateFrames(3);
        CHECK(f.isLoaded(home));
        CHECK(f.isLoaded(origin));
        CHECK(f.alive(rockUuid));
        CHECK(f.dirty(home));
        CHECK(f.dirty(origin));

        // Written without the entity here, not written with it there: now no file has it.
        {
            std::ifstream reader(f.sectorFile(home), std::ios::binary); // shares reading, not replacing
            REQUIRE(reader.is_open());
            CHECK_FALSE(f.worldService.saveWorld());
        }
        CHECK(f.savedUUIDs(origin).empty());
        CHECK_FALSE(f.unloadCheck(home).refusal.empty());
        CHECK_FALSE(f.worldService.unloadSector(0, home));
        CHECK(f.alive(rockUuid));

        REQUIRE(f.worldService.saveWorld());
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
        CHECK(f.unloadCheck(home).refusal.empty());
        CHECK(f.unloadCheck(origin).refusal.empty());
        REQUIRE(f.unloadAndWait(home, rockUuid));
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stone}));
        REQUIRE(f.loadAndWait(home));
        CHECK(f.alive(rockUuid));
    }

    TEST_CASE("VK-1845: an entity put under one of another sector keeps both sectors loaded until it is saved")
    {
        SavedStateFixture f("VertexForge_VK1845_UnloadReparented");
        f.createWorld();
        const auto cart = f.createSaved("Cart", originPosition);
        const auto crate = f.createSaved("Crate", homePosition);
        const uint64_t cartUuid = f.uuidOf(cart);
        const uint64_t crateUuid = f.uuidOf(crate);

        REQUIRE(f.reparent(crate, cart));
        CHECK(contains(f.unloadCheck(origin).refusal, "'Crate' came here from sector (2,1)"));
        CHECK(contains(f.unloadCheck(home).refusal, "'Crate' left this sector"));
        CHECK_FALSE(f.worldService.unloadSector(0, origin));
        CHECK_FALSE(f.worldService.unloadSector(0, home));
        f.updateFrames(3);
        CHECK(f.alive(crateUuid));

        REQUIRE(f.worldService.saveWorld());
        REQUIRE(f.unloadAndWait(origin, cartUuid));
        CHECK(f.worldService.unloadSector(0, home));
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.alive(crateUuid));
    }

    TEST_CASE("VK-1845: an entity on its way to a sector that is not loaded keeps its old sector loaded")
    {
        SavedStateFixture f("VertexForge_VK1845_UnloadWaiting");
        f.createWorld();
        const auto rock = f.createSaved("Rock", originPosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t stone = f.uuidOf(f.createSaved("Stone", homePosition));
        REQUIRE(f.unloadAndWait(home, stone));

        f.moveTo(rock, homePosition); // it waits: that sector's file is not in memory
        CHECK(contains(f.unloadCheck(origin).refusal, "'Rock' left this sector"));
        CHECK_FALSE(f.worldService.unloadSector(0, origin));

        REQUIRE(f.updateUntil([&] { return f.assigned(rockUuid); }));
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.worldService.unloadSector(0, origin));
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, stone}));
    }

    TEST_CASE("VK-1845: Save World clears the refusal to unload a sector whose child was saved in another one")
    {
        SavedStateFixture f("VertexForge_VK1845_ChildFromElsewhere");
        const auto [cart, crate] = f.openSceneWithCartAndCrate();
        REQUIRE(f.reparent(f.live(crate), f.live(cart)));
        REQUIRE(f.loadAndWait(origin));
        REQUIRE(f.worldService.saveWorld());
        REQUIRE(f.savedChildren(origin, cart) == 1);

        f.unmarkStaleCopies();
        f.reopenWorld({}); // the next session. The file of (2,1), which still has the crate, is read first.
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.loadAndWait(origin));
        CHECK(contains(f.unloadCheck(origin).refusal, "'Crate' came here from sector (2,1)"));
        CHECK(f.unloadCheck(origin).unsavedEdits);

        REQUIRE(f.worldService.saveWorld());
        CHECK(f.unloadCheck(origin).refusal.empty());
        CHECK_FALSE(f.unloadCheck(origin).unsavedEdits);
        CHECK(f.unloadCheck(home).refusal.empty());
        CHECK(f.savedUUIDs(home).empty());
        REQUIRE(f.unloadAndWait(origin, cart));
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.alive(crate));
    }

    // ---- An entity that hangs under another one goes with that one ----

    TEST_CASE("VK-1845: the edit-mode streamer unloads the old sector of an entity, not the entity under its new parent")
    {
        SavedStateFixture f("VertexForge_VK1845_ChildStreamer");
        const auto [cart, crate] = f.openSceneWithCartAndCrate();
        REQUIRE(f.reparent(f.live(crate), f.live(cart)));
        f.setIntensity(f.live(crate), 7.0f);
        REQUIRE(f.loadAndWait(origin));
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.staleCopiesInWorldFile() == 1); // that file was not read, and may have the crate too

        SUBCASE("the session ends here, and the next one reads that file first")
        {
            f.reopenWorld({f.live(cart)}); // and the crate with it
            REQUIRE_FALSE(f.alive(crate));
            REQUIRE(f.loadAndWait(home));
            CHECK_FALSE(f.alive(crate));
            REQUIRE(f.loadAndWait(origin));
            CHECK(f.intensityOf(crate) == 7.0f);
            REQUIRE(f.worldService.saveWorld());
            CHECK(f.savedUUIDs(home).empty());
            CHECK(f.savedChildren(origin, cart) == 1);
            return;
        }

        REQUIRE(f.loadAndWait(home)); // its file still has the crate: an old copy, which is skipped
        CHECK(f.listings(crate).empty());

        we::SetStreamingConfigOverrideCommand streaming;
        streaming.config.editModeStreaming = true;
        streaming.config.loadRadius = 1.0f; // sectors: (0,0) stays, (2,1) goes
        streaming.config.unloadRadius = 1.5f;
        f.dispatcher().execute(streaming);
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return !f.isLoaded(home); }));
        f.updateFrames(5);
        CHECK(f.isLoaded(origin));
        CHECK(f.alive(crate));

        // The next save with that sector loaded cleans its file.
        f.dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});
        REQUIRE(f.loadAndWait(home));
        CHECK(f.listings(crate).empty());
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(home).empty());
        CHECK(f.savedChildren(origin, cart) == 1);
    }

    TEST_CASE("VK-1845: an unload by hand leaves an entity alone that hangs under an always loaded one")
    {
        SavedStateFixture f("VertexForge_VK1845_ChildByHand");
        const auto [cart, crate] = f.openSceneWithCartAndCrate();
        f.setSpatiallyLoaded(f.live(cart), false);
        REQUIRE(f.reparent(f.live(crate), f.live(cart)));
        REQUIRE(f.worldService.saveWorld());
        REQUIRE(f.savedUUIDs(home) == Uuids{crate});

        REQUIRE(f.loadAndWait(home));
        CHECK(f.unloadCheck(home).unsavedEdits);
        CHECK(f.unloadCheck(home).refusal.empty());

        SUBCASE("before the save") {}
        SUBCASE("after the save")
        {
            REQUIRE(f.worldService.saveWorld());
            CHECK(f.savedUUIDs(home).empty());
            CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
        }
        REQUIRE(f.worldService.unloadSector(0, home));
        f.updateFrames(5);
        CHECK(f.alive(cart));
        CHECK(f.alive(crate));
    }

    TEST_CASE("VK-1845: streaming in Play leaves an entity alone that hangs under an always loaded one")
    {
        SavedStateFixture f("VertexForge_VK1845_ChildPlay");
        const auto [cart, crate] = f.openSceneWithCartAndCrate();
        f.setSpatiallyLoaded(f.live(cart), false);

        bool byScript = false;
        SUBCASE("it was put there before Play") { REQUIRE(f.reparent(f.live(crate), f.live(cart))); }
        SUBCASE("a script puts it there")
        {
            byScript = true;
            REQUIRE(f.loadAndWait(home)); // saved and clean, so Play reads it from the file
        }
        REQUIRE(f.worldService.saveWorld());
        REQUIRE(f.savedUUIDs(home) == Uuids{crate});

        f.play();
        f.lookFrom(homePosition);
        REQUIRE(f.updateUntil([&] { return f.isLoaded(home); }));
        REQUIRE(f.alive(crate));
        if (byScript)
        {
            f.checkOnlyIn(crate, home);
            REQUIRE(f.reparent(f.live(crate), f.live(cart)));
        }
        f.lookFrom(glm::vec3(-5000.0f, 0.0f, 0.0f));
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Unloaded; }));
        f.updateFrames(5);
        CHECK(f.alive(crate));

        f.lookFrom(homePosition); // its file still has the crate
        REQUIRE(f.updateUntil([&] { return f.isLoaded(home); }));
        CHECK(f.listings(crate).empty());
        CHECK_FALSE(f.dirty(home)); // Play dirties nothing: that would pin the sector
        f.lookFrom(glm::vec3(-5000.0f, 0.0f, 0.0f));
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Unloaded; }));
        f.updateFrames(5);
        CHECK(f.alive(crate));
    }

    // ---- An undo or a redo gives an entity its old uuid back, by which the service may know it as deleted ----

    TEST_CASE("VK-1963: an entity that an undo or a redo brought back is once in the sector files")
    {
        using mcp::undo::EntityLifetimeUndo;
        SavedStateFixture f("VertexForge_VK1963_UndoSectorFiles");
        mcp::undo::EntityIdRemap::instance().clear();
        f.createWorld();
        const uint64_t pebble = f.uuidOf(f.createSaved("Pebble", originPosition));
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockId = f.uuidOf(rock);
        const uint64_t moss = f.uuidOf(f.createEntity("Moss", glm::vec3(0.0f), rock));
        f.updateFrames(1);
        const auto made = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Created, rock);
        const auto saveWithout = [&]
        {
            REQUIRE_FALSE(f.alive(rockId));
            REQUIRE(f.worldService.saveWorld());
            REQUIRE(f.savedUUIDs(origin) == Uuids{pebble});
        };

        SUBCASE("made, undone, made again")
        {
            made->undo();
            made->execute();
        }
        SUBCASE("made, saved, undone, saved, made again")
        {
            REQUIRE(f.worldService.saveWorld());
            made->undo();
            saveWithout();
            made->execute();
        }
        SUBCASE("deleted, saved, undone")
        {
            REQUIRE(f.worldService.saveWorld());
            const auto deleted = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, rock);
            deleted->execute();
            saveWithout();
            deleted->undo();
        }
        SUBCASE("deleted, its sector unloaded, undone")
        {
            REQUIRE(f.worldService.saveWorld());
            f.setIntensity(rock, 7.0f); // the file has the rock without it
            const auto deleted = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, rock);
            deleted->execute();
            REQUIRE(f.unloadAndWait(origin, pebble)); // gives the delete up
            REQUIRE(f.savedUUIDs(origin) == sorted({pebble, rockId}));
            deleted->undo();
            REQUIRE(f.updateUntil([&] { return f.isLoaded(origin); })); // the rock asks for it
            CHECK(f.intensityOf(rockId) == 7.0f);
        }

        REQUIRE(f.updateUntil([&] { return f.assigned(rockId); }));
        f.checkOnlyIn(rockId, origin);
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(origin) == sorted({pebble, rockId}));
        CHECK(f.savedChildren(origin, rockId) == 1);
        CHECK(f.staleCopiesInWorldFile() == 0);
        CHECK_FALSE(f.unloadCheck(origin).unsavedEdits);

        f.reopenWorld({f.live(rockId), f.live(pebble)});
        REQUIRE_FALSE(f.alive(moss));
        REQUIRE(f.loadAndWait(origin));
        CHECK(f.alive(rockId));
        CHECK(f.alive(moss));
        mcp::undo::EntityIdRemap::instance().clear();
    }

    // ---- Changing the sector size ----

    TEST_CASE("VK-1845: a repartition keeps an entity that waits for its sector, and what hangs under it")
    {
        SavedStateFixture f("VertexForge_VK1845_RepartitionWaiting");
        const auto [cart, crate] = f.openSceneWithCartAndCrate();
        REQUIRE(f.reparent(f.live(crate), f.live(cart))); // no save writes it: neither sector is loaded

        REQUIRE(f.repartition(50.0f));
        REQUIRE(f.alive(cart));
        REQUIRE(f.alive(crate));

        const world::SectorCoord now(1, 1);
        REQUIRE(f.updateUntil([&] { return f.assigned(cart); }));
        f.checkOnlyIn(cart, now);
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(now) == Uuids{cart});
        CHECK(f.savedChildren(now, cart) == 1);

        // The repartition wrote the crate's old copy into the file of its new sector.
        f.reopenWorld({f.live(cart)});
        REQUIRE_FALSE(f.alive(crate));
        REQUIRE(f.loadAndWait(world::SectorCoord(5, 3)));
        CHECK_FALSE(f.alive(crate));
        REQUIRE(f.loadAndWait(now));
        CHECK(f.alive(crate));
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(world::SectorCoord(5, 3)).empty());
        CHECK(f.savedChildren(now, cart) == 1);
    }

    TEST_CASE("VK-1845: a repartition does not forget the entities that no sector file has")
    {
        SavedStateFixture f("VertexForge_VK1845_RepartitionUnsaved");
        f.createWorld();
        const auto rock = f.createSaved("Rock", originPosition);
        uint64_t uuid = f.uuidOf(rock);
        const uint64_t stone = f.uuidOf(f.createSaved("Stone", homePosition));
        const world::SectorCoord now(5, 3);

        SUBCASE("one that waits for its sector")
        {
            REQUIRE(f.unloadAndWait(home, stone));
            f.moveTo(rock, homePosition);
            REQUIRE(f.fileStatus().waitingEntities == 1);
            REQUIRE(f.repartition(50.0f)); // it loads its new sector by itself
        }
        SUBCASE("a new one")
        {
            uuid = f.uuidOf(f.createEntity("Barrel", homePosition));
            f.updateFrames(1);
            CHECK(f.fileStatus().unsavedEntities == 1);
            REQUIRE(f.repartition(50.0f)); // the save before it writes the entity, so it streams with its sector
            REQUIRE(f.loadAndWait(now));
        }
        REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
        f.checkOnlyIn(uuid, now);
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(now) == sorted({uuid, stone}));
        CHECK(f.fileStatus().unsavedEntities == 0);
    }

    TEST_CASE("VK-1845: what an unload by hand would give up")
    {
        SavedStateFixture f("VertexForge_VK1845_UnloadCheck");
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits); // no world is open
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.updateFrames(1);
        CHECK(f.unloadCheck(home).unsavedEdits); // never saved
        REQUIRE(f.worldService.saveWorld());
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits);

        f.setIntensity(lamp, 5.0f); // sets no dirty flag
        CHECK(f.unloadCheck(home).unsavedEdits);
        CHECK(f.unloadCheck(home).refusal.empty()); // the user may give an edit up
        CHECK_FALSE(f.unloadCheck(world::SectorCoord(9, 9)).unsavedEdits);
        CHECK_FALSE(f.unloadCheck(home, 3).unsavedEdits); // no such grid

        REQUIRE(f.unloadAndWait(home, uuid));
        CHECK_FALSE(f.unloadCheck(home).unsavedEdits);
    }

    // ---- Loading ----

    TEST_CASE("VK-1845: an entity whose position belongs to another sector never gets out of its file")
    {
        SavedStateFixture f("VertexForge_VK1845_LoadedElsewhere");
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const auto pebble = f.createEntity("Pebble", originPosition);
        const auto stone = f.createEntity("Stone", homePosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t pebbleUuid = f.uuidOf(pebble);
        const uint64_t stoneUuid = f.uuidOf(stone);
        f.updateFrames(1);
        // By code that announces no move: the file of (0,0) now has an entity that stands in (2,1).
        f.registry().get<components::TransformComponent>(f.raw(rock)).position = homePosition;
        REQUIRE(f.worldService.saveWorld());
        REQUIRE(f.savedUUIDs(origin) == sorted({rockUuid, pebbleUuid}));
        f.reopenWorld({rock, pebble, stone});

        SUBCASE("that sector is not loaded")
        {
            const std::string homeBytes = bytesOf(f.sectorFile(home));
            REQUIRE(f.loadAndWait(origin));
            f.checkOnlyIn(rockUuid, origin);
            CHECK_FALSE(f.dirty(origin)); // loading edits nothing
            CHECK_FALSE(f.dirty(home));

            f.moveTo(f.live(pebbleUuid), glm::vec3(60.0f, 0.0f, 50.0f));
            REQUIRE(f.worldService.saveWorld());
            CHECK(f.savedUUIDs(origin) == sorted({rockUuid, pebbleUuid}));
            CHECK(bytesOf(f.sectorFile(home)) == homeBytes);
        }
        SUBCASE("that sector is loaded")
        {
            REQUIRE(f.loadAndWait(home));
            REQUIRE(f.loadAndWait(origin));
            f.checkOnlyIn(rockUuid, home);
            CHECK(f.dirty(origin));
            CHECK(f.dirty(home));
            CHECK_FALSE(f.worldService.unloadSector(0, home)); // only the file of (0,0) has it yet

            REQUIRE(f.worldService.saveWorld());
            CHECK(f.savedUUIDs(origin) == Uuids{pebbleUuid});
            CHECK(f.savedUUIDs(home) == sorted({rockUuid, stoneUuid}));
        }
    }

    TEST_CASE("VK-1845: a path that another machine wrote is no edit")
    {
        SavedStateFixture f("VertexForge_VK1845_ForeignPath");
        f.createWorld();
        const auto rock = f.createEntity("Rock", homePosition);
        f.registry().emplace<components::MeshComponent>(f.raw(rock)).meshRef =
            asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());

        int references = 0;
        f.rewriteFile(home, [&](nlohmann::json& entity)
        {
            for (auto& [name, component] : entity.at("components").items())
            {
                if (!component.is_object() || !component.contains("meshRef"))
                    continue;
                component["meshRefPath"] = "D:/elsewhere/assets/rock.vfMesh";
                ++references;
            }
        });
        REQUIRE(references == 1);
        const std::string before = bytesOf(f.sectorFile(home));
        f.reopenWorld({}); // the entity stays alive, so it is compared with the file

        REQUIRE(f.loadAndWait(home));
        CHECK(f.fileStatus(true).dirtySectors[0].empty());
        REQUIRE(f.worldService.saveWorld());
        CHECK(bytesOf(f.sectorFile(home)) == before);
    }

    TEST_CASE("VK-1845: the data of a plugin that is not loaded stays in the file of a sector nobody edited")
    {
        const LoggedErrors log;
        const auto warnings = [&]
        { return log.count("the data of plugin components that are not loaded: Health", util::LogLevel::Warning); };
        SavedStateFixture f("VertexForge_VK1845_PluginData");
        f.createWorld();
        const auto lamp = f.createEntity("Lamp", homePosition);
        const uint64_t uuid = f.uuidOf(lamp);
        f.createEntity("Bulb", glm::vec3(0.0f), lamp);
        f.registry().emplace<components::PointLightComponent>(f.raw(lamp));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());
        f.rewriteFile(home, [](nlohmann::json& entity)
        { entity.at("children").at(0)["components"]["plugin:Health"] = {{"points", 5}}; });
        const std::string before = bytesOf(f.sectorFile(home));

        SUBCASE("the entity was alive before its sector loaded") { f.reopenWorld({}); }
        SUBCASE("the entity comes from the file") { f.reopenWorld({lamp}); }
        SUBCASE("the plugin is loaded, so somebody removed the component")
        {
            f.dispatcher().registerQueryHandler<events::scene::GetPluginComponentTypesQuery>(
                [](const events::scene::GetPluginComponentTypesQuery&)
                { return nlohmann::json::array({{{"name", "Health"}}}); });
            f.reopenWorld({});
            REQUIRE(f.loadAndWait(home));
            CHECK(f.fileStatus(true).dirtySectors[0] == Coords{home});
            REQUIRE(f.worldService.saveWorld());
            CHECK(warnings() == 0);
            return;
        }

        REQUIRE(f.loadAndWait(home));
        CHECK(f.fileStatus(true).dirtySectors[0].empty());
        REQUIRE(f.worldService.saveWorld());
        CHECK(bytesOf(f.sectorFile(home)) == before);
        CHECK(warnings() == 0);

        f.setIntensity(f.live(uuid), 5.0f);
        REQUIRE(f.worldService.saveWorld());
        CHECK(warnings() == 1);
        f.setIntensity(f.live(uuid), 6.0f);
        REQUIRE(f.worldService.saveWorld());
        CHECK(warnings() == 1); // there is nothing left to lose
    }

    TEST_CASE("VK-1845: a file whose root has no numeric uuid loads, also with data of a plugin that is not loaded")
    {
        SavedStateFixture f("VertexForge_VK1845_TextUuid");
        f.createWorld();
        const auto rock = f.createSaved("Rock", homePosition);
        f.rewriteFile(home, [](nlohmann::json& entity)
        {
            entity["uuid"] = "text";
            entity["components"]["plugin:Health"] = {{"points", 5}};
        });
        f.reopenWorld({rock});
        bool loaded = false;
        CHECK_NOTHROW(loaded = f.loadAndWait(home));
        CHECK(loaded);
    }

    // ---- A sector that could be read only in part ----

    TEST_CASE("VK-1845: a sector with an entity that could not be read is never saved over its file")
    {
        const LoggedErrors errors;
        SavedStateFixture f("VertexForge_VK1845_Incomplete");
        f.createWorld();
        const auto rock = f.createEntity("Rock", homePosition);
        const auto tower = f.createEntity("Tower", homePosition);
        const auto flag = f.createEntity("Flag", glm::vec3(0.0f), tower);
        const uint64_t rockUuid = f.uuidOf(rock);
        const uint64_t towerUuid = f.uuidOf(tower);
        const uint64_t flagUuid = f.uuidOf(flag);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());
        const std::string file = f.sectorFile(home);
        const std::string healthy = bytesOf(file);

        bool rootIsBroken = false;
        SUBCASE("a child") {}
        SUBCASE("the root itself") { rootIsBroken = true; }
        f.rewriteFile(home, [&](nlohmann::json& entity)
        {
            if (entity.at("uuid").get<uint64_t>() == towerUuid)
                (rootIsBroken ? entity : entity.at("children").at(0))["name"] = 5; // a deserializer throws
        });
        const std::string broken = bytesOf(file);
        f.reopenWorld({rock, tower});
        int loads = 0;
        f.dispatcher().subscribe<we::SectorLoadedNotification>([&loads](const we::SectorLoadedNotification&) { ++loads; });
        REQUIRE(f.loadAndWait(home));
        CHECK(f.alive(rockUuid));
        CHECK_FALSE(f.alive(towerUuid)); // not the half of it: Save Scene would write that
        CHECK_FALSE(f.alive(flagUuid));
        CHECK(f.contents(home).summary.incomplete);
        REQUIRE(f.worldService.saveWorld()); // nothing was edited
        CHECK(bytesOf(file) == broken);

        f.moveTo(f.live(rockUuid), glm::vec3(260.0f, 0.0f, 150.0f));
        CHECK_FALSE(f.worldService.saveWorld());
        CHECK(errors.count("Sector (2,1) on grid 0 was not saved") == 1);
        CHECK(bytesOf(file) == broken);
        CHECK(f.fileStatus().dirtySectors[0] == Coords{home}); // it still has something to save

        // It does not join a sector that cannot be saved, and reading the file again and again would not help.
        const uint64_t added = f.uuidOf(f.createEntity("Added", homePosition));
        REQUIRE(f.settle());
        CHECK_FALSE(f.assigned(added));
        CHECK(f.isLoaded(home));
        CHECK(f.alive(rockUuid));
        CHECK(loads == 1);
        // Logged by the service, which names the sector.
        CHECK(errors.count(std::format("Entity '{}' (uuid {}) of sector (2,1) on grid 0 could not be read",
                                       rootIsBroken ? "Unnamed" : "Tower", towerUuid)) == 1);
        CHECK(errors.count("Repair the sector's file, then unload the sector and load it again") == 1);

        // Repaired and read again. That gives up the edit, as every unload by hand does.
        CHECK(f.unloadCheck(home).refusal.empty());
        REQUIRE(f.unloadAndWait(home, rockUuid));
        overwrite(file, healthy);
        REQUIRE(f.loadAndWait(home));
        CHECK(f.alive(towerUuid));
        CHECK(f.alive(flagUuid));
        CHECK_FALSE(f.contents(home).summary.incomplete);
        REQUIRE(f.updateUntil([&] { return f.assigned(added); }));
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(home) == sorted({rockUuid, towerUuid, added}));
    }

    TEST_CASE("VK-1845: an entity moved into a sector that then cannot be saved is not lost")
    {
        SavedStateFixture f("VertexForge_VK1845_IntoIncomplete");
        f.createWorld();
        const auto rock = f.createSaved("Rock", originPosition);
        const auto tower = f.createSaved("Tower", homePosition);
        const uint64_t rockUuid = f.uuidOf(rock);
        f.rewriteFile(home, [](nlohmann::json& entity) { entity["name"] = 5; });
        f.reopenWorld({rock, tower});
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.loadAndWait(origin));

        f.moveTo(f.live(rockUuid), homePosition);
        f.updateFrames(3);
        CHECK_FALSE(f.assigned(rockUuid)); // it waits
        CHECK(contains(f.unloadCheck(origin).refusal, "'Rock' left this sector"));
        CHECK_FALSE(f.worldService.unloadSector(0, origin));
        CHECK(f.worldService.unloadSector(0, home)); // this is how the file gets read again
        f.updateFrames(3);
        CHECK(f.alive(rockUuid));
    }

    TEST_CASE("VK-1845: converting to a flat scene says when an entity could not be read")
    {
        const LoggedErrors errors;
        SavedStateFixture f("VertexForge_VK1845_FlattenIncomplete");
        f.createWorld();
        const auto rock = f.createSaved("Rock", homePosition);
        f.rewriteFile(home, [](nlohmann::json& entity) { entity["name"] = 5; });
        const std::string broken = bytesOf(f.sectorFile(home));
        const fs::path fileName = fs::path(f.sectorFile(home)).filename();
        f.reopenWorld({rock});

        REQUIRE(f.worldService.convertWorldToFlat());
        CHECK(errors.count("[Flatten] Some entities could not be read") == 1);
        CHECK(bytesOf(f.project / "sectors.bak" / fileName) == broken);
    }

    // ---- Small streaming gaps (VK-1953) ----

    TEST_CASE("VK-1953: a sector whose read was cancelled loads on the next request")
    {
        std::optional<HeldReads> held(std::in_place);
        SavedStateFixture f("VertexForge_VK1953_Cancelled");
        f.createWorld();
        const auto rock = f.createSaved("Rock", homePosition);
        const uint64_t uuid = f.uuidOf(rock);
        f.reopenWorld({rock});
        f.updateFrames(2);
        REQUIRE_FALSE(f.alive(uuid));

        we::SetStreamingConfigOverrideCommand command;
        command.config = f.dispatcher().query(we::GetPersistedStreamingConfigQuery{});
        command.config.editModeStreaming = true;
        command.config.loadRadius = 1.0f; // home is 2.2 sectors away: it is only prefetched
        command.config.prefetchRadius = 4.0f;
        command.config.unloadRadius = 6.0f;
        f.dispatcher().execute(command);
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return f.stateOf(home) == SectorState::Prefetching; }));

        REQUIRE(f.worldService.unloadSector(0, home));
        REQUIRE(f.stateOf(home) == SectorState::Unloaded);
        CHECK(f.streaming().pendingFileLoads == 0);
        CHECK(f.worldService.loadSector(0, home));
        CHECK(f.stateOf(home) == SectorState::Loading);
        CHECK(f.streaming().pendingFileLoads == 1);

        held.reset();
        REQUIRE(f.updateUntil([&] { return f.isLoaded(home) && f.alive(uuid); }));
        REQUIRE(f.settle());
        CHECK(f.contents(home).entities.size() == 1);
    }

    TEST_CASE("VK-1953: a selected child keeps the sector of its root loaded")
    {
        SavedStateFixture f("VertexForge_VK1953_SelectedChild");
        f.createWorld();
        const auto house = f.createEntity("House", homePosition);
        const auto door = f.createEntity("Door", glm::vec3(1.0f, 0.0f, 0.0f), house);
        const uint64_t uuid = f.uuidOf(door);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());

        events::scene::SelectEntityCommand select;
        select.entity = door;
        f.dispatcher().execute(select);
        f.setEditModeStreaming();
        REQUIRE(f.setCentre(glm::vec3(5000.0f, 0.0f, 5000.0f)));
        REQUIRE(f.settle());
        CHECK(f.isLoaded(home));
        CHECK(f.alive(uuid));

        select.entity.reset();
        f.dispatcher().execute(select);
        CHECK(f.updateUntil([&] { return !f.alive(uuid); }));
    }

    TEST_CASE("VK-1953: a camera in another sector ends 'settled' before the next frame")
    {
        SavedStateFixture f("VertexForge_VK1953_CameraJump");
        f.createWorld();
        const uint64_t uuid = f.uuidOf(f.createSaved("Rock", homePosition));
        const glm::vec3 away(2000.0f, 0.0f, 2000.0f);

        REQUIRE(f.settle());
        f.lookFrom(away);
        CHECK(f.streaming().settled); // nothing streams in Edit
        f.lookFrom(originPosition);

        f.play();
        REQUIRE(f.settle());
        REQUIRE(f.alive(uuid));
        f.lookFrom(originPosition + glm::vec3(10.0f, 0.0f, 10.0f));
        CHECK(f.streaming().settled); // the same sector

        f.lookFrom(away);
        CHECK_FALSE(f.streaming().settled);
        REQUIRE(f.settle());
        CHECK_FALSE(f.alive(uuid));
    }

    // ---- HLOD reads ----

    TEST_CASE("VK-1845: HLOD reads end with the streaming that asked for them")
    {
        const HeldReads held;
        SavedStateFixture f("VertexForge_VK1845_HlodReads");
        const world::HLODCellCoord cell(8, 0, 0); // of one sector, 8 sectors away: inside the first tier's ring
        const std::string bake = (f.project / "cell_8_0_hlod0.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(bake, hlod_test::triangleBake()));

        world::WorldDefinition definition;
        definition.name = "Baked";
        definition.primaryGrid().sectorConfig.sectorWorldSize = 100.0f;
        definition.hlodConfig = world::HLODConfig::defaultConfig();
        definition.hlodConfig.enabled = true;
        definition.hlodCells[cell] = bake;
        REQUIRE(world::WorldDefinitionSerialization::save(definition, f.worldPath()));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        f.setEditModeStreaming();
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return f.streaming().pendingHlodLoads > 0; }));
        CHECK_FALSE(f.streaming().settled);

        SUBCASE("streaming is switched off")
        {
            we::ClearStreamingConfigOverrideCommand command;
            f.dispatcher().execute(command);
            REQUIRE_FALSE(f.streaming().streamingActive);
        }
        SUBCASE("HLOD is switched off")
        {
            events::world::hlod::SetHLODConfigCommand command;
            command.config = world::HLODConfig::defaultConfig(); // not enabled
            f.dispatcher().execute(command);
        }
        REQUIRE(f.settle());
        CHECK(f.streaming().pendingHlodLoads == 0);
        world::SectorConfig target;
        target.sectorWorldSize = 50.0f;
        CHECK(f.worldService.previewRepartition(0, target).refusal.empty());
    }

    TEST_CASE("VK-1955: a proxy goes with what shows it")
    {
        using Register = events::render::hlodmesh::RegisterHLODMeshCommand;
        using Release = events::render::hlodmesh::ReleaseHLODMeshCommand;
        SavedStateFixture f("VertexForge_VK1955_ProxyGoes");
        std::vector<std::string> uploaded;
        f.dispatcher().registerCommandHandler<Register>([&uploaded](const Register& command)
        {
            uploaded.push_back(fs::path(command.meshKey).filename().string());
            return true;
        });
        f.dispatcher().registerCommandHandler<Release>([&uploaded](const Release& command)
            { std::erase(uploaded, fs::path(command.meshKey).filename().string()); });
        const auto proxies = [&f] { return f.registry().view<components::HLODProxyComponent>().size(); };

        // A world with a bake in the first tier's ring around the origin.
        const auto writeWorld = [&f](const char* name)
        {
            const std::string bake = (f.project / name).string() + ".vfHLOD";
            REQUIRE(world::HLODSerialization::save(bake, hlod_test::triangleBake()));
            world::WorldDefinition definition;
            definition.name = name;
            definition.primaryGrid().sectorConfig.sectorWorldSize = 100.0f;
            definition.hlodConfig = world::HLODConfig::defaultConfig();
            definition.hlodConfig.enabled = true;
            definition.hlodCells[world::HLODCellCoord(8, 0, 0)] = bake;
            const std::string path = (f.project / name).string() + ".vfworld";
            REQUIRE(world::WorldDefinitionSerialization::save(definition, path));
            return path;
        };
        REQUIRE(f.worldService.loadWorld(writeWorld("First")));
        f.setEditModeStreaming();
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return proxies() == 1; }));
        REQUIRE(uploaded == std::vector<std::string>{"First.vfHLOD"});

        const auto openInPlay = [&f](const std::string& path)
        {
            f.play();
            we::LoadWorldCommand load;
            load.filePath = path;
            REQUIRE(f.dispatcher().execute(load));
        };
        SUBCASE("HLOD is switched off")
        {
            events::world::hlod::SetHLODConfigCommand command;
            command.config = world::HLODConfig::defaultConfig(); // not enabled
            f.dispatcher().execute(command);
        }
        SUBCASE("streaming is switched off")
        {
            f.dispatcher().execute(we::ClearStreamingConfigOverrideCommand{});
            REQUIRE_FALSE(f.streaming().streamingActive);
        }
        SUBCASE("a world without HLOD is opened in Play") { openInPlay(f.writeOtherWorld()); }
        SUBCASE("a world is created")
        {
            fs::create_directories(f.project / "new");
            REQUIRE(f.worldService.createWorld("New", (f.project / "new" / "New.vfworld").string(), {}, {}));
            CHECK(proxies() == 0); // before the next frame
        }
        SUBCASE("a world with a bake of the same cell is opened in Play")
        {
            openInPlay(writeWorld("Second"));
            CHECK(proxies() == 0);
            REQUIRE(f.updateUntil([&] { return proxies() == 1; }));
            CHECK(uploaded == std::vector<std::string>{"Second.vfHLOD"});
            return; // doctest finds no subcase behind this one
        }
        f.updateFrames(1);
        CHECK(proxies() == 0);
        CHECK(uploaded.empty());
    }

    TEST_CASE("VK-1955: a proxy stays whole until what takes its place is shown")
    {
        using Register = events::render::hlodmesh::RegisterHLODMeshCommand;
        using Release = events::render::hlodmesh::ReleaseHLODMeshCommand;
        SavedStateFixture f("VertexForge_VK1955_Handover");
        f.dispatcher().registerCommandHandler<Register>([](const Register&) { return true; });
        f.dispatcher().registerCommandHandler<Release>([](const Release&) {});

        f.createWorld();
        const world::SectorCoord sector(10, 0);
        const auto rock = f.createSaved("Rock", glm::vec3(1050.0f, 0.0f, 50.0f));
        f.worldService.clearWorld();
        REQUIRE(f.deleteEntity(rock));

        const world::HLODCellCoord middle(5, 0, 1); // the sectors (10,0) to (11,1)
        const std::vector<world::HLODCellCoord> finer{{10, 0, 0}, {11, 0, 0}, {10, 1, 0}, {11, 1, 0}};
        world::WorldDefinition definition = f.worldFile();
        definition.hlodConfig = world::HLODConfig::defaultConfig();
        definition.hlodConfig.enabled = true;
        const auto bakeOf = [&f](const world::HLODCellCoord& cell)
            { return (f.project / std::format("{}_{}_{}.vfHLOD", cell.x, cell.z, cell.tier)).string(); };
        const auto addBake = [&](const world::HLODCellCoord& cell)
        {
            REQUIRE(world::HLODSerialization::save(bakeOf(cell), hlod_test::triangleBake()));
            definition.hlodCells[cell] = bakeOf(cell);
        };
        addBake(middle);
        std::ranges::for_each(finer, addBake);
        REQUIRE(world::WorldDefinitionSerialization::save(definition, f.worldPath()));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        // 0 = whole, nothing = no proxy.
        const auto alphaOf = [&f](const world::HLODCellCoord& cell) -> std::optional<float>
        {
            for (const auto entity : f.registry().view<components::HLODProxyComponent>())
            {
                const auto& proxy = f.registry().get<components::HLODProxyComponent>(entity);
                if (world::HLODCellCoord(proxy.cellX, proxy.cellZ, proxy.tier) == cell)
                    return proxy.crossfadeAlpha;
            }
            return std::nullopt;
        };
        const auto finerAreWhole = [&]
            { return std::ranges::all_of(finer, [&](const auto& cell) { return alphaOf(cell) == 0.0f; }); };
        const auto frame = [&f]
        {
            f.updateFrames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        const auto staysWhole = [&]
        {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(700); // longer than a fade
            while (std::chrono::steady_clock::now() < end)
            {
                frame();
                if (alphaOf(middle) != 0.0f)
                    return false;
            }
            return true;
        };
        // Whether the ground was whole in every frame until the proxy was gone.
        const auto leavesBehind = [&](const std::function<bool()>& successorIsWhole)
        {
            bool whole = true;
            for (int i = 0; i < 1000 && alphaOf(middle); ++i)
            {
                frame();
                whole = whole && (alphaOf(middle) == 0.0f || successorIsWhole());
            }
            return whole && !alphaOf(middle);
        };

        const glm::vec3 closer(250.0f, 0.0f, 50.0f); // from here the finer tier shows that ground
        f.setEditModeStreaming();
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return alphaOf(middle) == 0.0f; }));

        std::optional<HeldReads> held(std::in_place);
        bool finerShowsIt = true;
        SUBCASE("the finer tier")
        {
            REQUIRE(f.setCentre(closer));
            CHECK(staysWhole());
            held.reset();
            CHECK(leavesBehind(finerAreWhole));
        }
        SUBCASE("a sector")
        {
            REQUIRE(f.setCentre(glm::vec3(850.0f, 0.0f, 50.0f)));
            CHECK(staysWhole());
            CHECK(f.stateOf(sector) == SectorState::Loading);
            held.reset();
            CHECK(leavesBehind([&] { return f.isLoaded(sector); }));
            finerShowsIt = false; // no return: doctest would not see the subcases below
        }
        SUBCASE("the camera turns back before that")
        {
            REQUIRE(f.setCentre(closer));
            CHECK(staysWhole());
            REQUIRE(f.setCentre(originPosition));
            CHECK(staysWhole());
            held.reset();
            CHECK(staysWhole());
            CHECK(f.registry().view<components::HLODProxyComponent>().size() == 1);
            finerShowsIt = false;
        }
        SUBCASE("bakes that cannot be read do not hold it back")
        {
            REQUIRE(f.setCentre(closer));
            CHECK(staysWhole());
            for (const auto& cell : finer)
                overwrite(bakeOf(cell), "no bake");
            held.reset();
            leavesBehind([] { return true; });
            CHECK_FALSE(alphaOf(middle).has_value());
            finerShowsIt = false;
        }
        SUBCASE("HLOD is switched off and on meanwhile")
        {
            REQUIRE(f.setCentre(closer));
            CHECK(staysWhole());
            events::world::hlod::SetHLODConfigCommand command;
            command.config = definition.hlodConfig;
            command.config.enabled = false;
            f.dispatcher().execute(command);
            f.updateFrames(1);
            CHECK_FALSE(alphaOf(middle).has_value());
            held.reset();
            command.config.enabled = true;
            f.dispatcher().execute(command);
        }
        SUBCASE("Play starts and stops meanwhile")
        {
            REQUIRE(f.setCentre(closer));
            CHECK(staysWhole());
            f.play();
            f.updateFrames(3);
            f.stop();
            f.switchScene(f.worldPath()); // the restore
            held.reset();
            f.setEditModeStreaming();
            REQUIRE(f.setCentre(closer));
        }

        if (finerShowsIt)
        {
            for (int i = 0; i < 1000 && !(finerAreWhole() && !alphaOf(middle)); ++i)
                frame();
            CHECK(finerAreWhole());
            CHECK_FALSE(alphaOf(middle).has_value());
        }
    }

    TEST_CASE("VK-1955: an HLOD bake that cannot be shown is not read again in every frame")
    {
        using Register = events::render::hlodmesh::RegisterHLODMeshCommand;
        SavedStateFixture f("VertexForge_VK1955_HlodRetry");
        const std::string bake = (f.project / "cell_8_0_hlod0.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(bake, hlod_test::triangleBake()));

        world::WorldDefinition definition;
        definition.name = "Baked";
        definition.primaryGrid().sectorConfig.sectorWorldSize = 100.0f;
        definition.hlodConfig = world::HLODConfig::defaultConfig();
        definition.hlodConfig.enabled = true;
        definition.hlodCells[world::HLODCellCoord(8, 0, 0)] = bake; // inside the first tier's ring

        int uploads = 0;
        int expectedUploads = 0;
        const auto refuse = [&]
        {
            // Only the second time there is room.
            f.dispatcher().registerCommandHandler<Register>([&uploads](const Register&) { return ++uploads > 1; });
        };
        SUBCASE("nothing draws proxies, as in a shipped game") {}
        SUBCASE("the renderer has no room")
        {
            refuse();
            expectedUploads = 1;
        }
        SUBCASE("the budget has no room")
        {
            refuse();
            definition.primaryGrid().streamingConfig.maxHLODProxyBytes = 1;
        }
        SUBCASE("the file is damaged") { std::ofstream(bake, std::ios::binary) << "no bake"; }
        REQUIRE(world::WorldDefinitionSerialization::save(definition, f.worldPath()));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        std::atomic<int> reads = 0;
        struct CountedReads
        {
            explicit CountedReads(std::atomic<int>& reads)
            {
                serialization::setSerializationFileAccess(
                    {[](const std::string&) { return std::nullopt; },
                     [&reads](const std::string& path)
                     {
                         ++reads;
                         std::ifstream file(path, std::ios::binary);
                         return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
                     },
                     [](const std::string& path) { return std::filesystem::exists(path); }, [] { return false; }});
            }
            ~CountedReads()
            {
                serialization::resetSerializationFileAccess();
                events::EventDispatcher::instance().unregisterCommandHandler<Register>();
            }
        } const counted(reads);

        f.setEditModeStreaming();
        REQUIRE(f.setCentre(originPosition));
        REQUIRE(f.updateUntil([&] { return reads > 0 && f.streaming().pendingHlodLoads == 0; }));
        for (int frame = 0; frame < 20; ++frame)
        {
            f.updateFrames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(reads == 1);
        CHECK(uploads == expectedUploads);

        if (expectedUploads == 0)
            return;
        // It is asked for again after a pause of 5 seconds, and then shown.
        const auto giveUpAt = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (uploads < 2 && std::chrono::steady_clock::now() < giveUpAt)
        {
            f.updateFrames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        f.updateFrames(20);
        CHECK(uploads == 2);
        CHECK(reads == 2);
    }
}
