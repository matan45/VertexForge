#include <doctest.h>

#include "test_world_service_fixture.hpp"

// VK-1846: every root entity created in World mode gets a sector: a prefab, a paste, an undo and a
// duplicate as much as Create Entity. The assignment waits for WorldSectorServiceImpl::update(), so it
// sees the final position and the sandbox tags, and it loads a sector that has a file before it adds to
// it: Save World would otherwise replace that file with only the new entity.
// VK-1865: a world that opens after Play was announced (the Runtime's order) streams as Play.
// VK-1866: a root that is alive before its sector loads is mapped to a sector by its live position, and
// neither loading nor gameplay moves make a sector dirty.
// VK-1889: a scene that a script loads in Play does not cost the edited world its unsaved entities
// (test_play_scene_restore.cpp runs the real Play and Stop).

using world_test::WorldServiceFixture;
using services::EditorMode;

namespace
{
    const world::SectorCoord dropSector(1, 2);
    const glm::vec3 dropPosition(150.0f, 0.0f, 250.0f);
}

TEST_SUITE("WorldPrefabSector")
{
    TEST_CASE("VK-1846: an entity instantiated from JSON gets the sector under it")
    {
        WorldServiceFixture f("VertexForge_VK1846_Json");
        f.createWorld();
        const std::string json = f.jsonAt(dropPosition);
        f.updateFrames(1);

        const uint64_t uuid = f.uuidOf(f.instantiate(json));
        f.updateFrames(1);

        f.checkOnlyIn(uuid, dropSector);
        const auto* sector = f.worldService.getSectorManager().getSector(dropSector);
        CHECK(sector->dirty);
        CHECK(sector->state == world::SectorState::Loaded);

        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{uuid});
    }

    TEST_CASE("VK-1846: a prefab dropped in the viewport joins only the sector it lands in")
    {
        WorldServiceFixture f("VertexForge_VK1846_Prefab");
        f.createWorld();
        const std::string prefab = (f.project / "rock.vfPrefab").string();
        const auto source = f.createEntity("Rock", glm::vec3(10.0f, 0.0f, 10.0f));
        events::scene::SavePrefabCommand save;
        save.entity = source;
        save.filePath = prefab;
        REQUIRE(events::EventDispatcher::instance().execute(save));

        // The viewport loads the prefab first and moves it to the drop point afterwards.
        events::scene::LoadPrefabCommand load;
        load.filePath = prefab;
        const auto dropped = events::EventDispatcher::instance().execute(load);
        REQUIRE(dropped.has_value());
        f.moveTo(*dropped, dropPosition);
        f.updateFrames(1);

        f.checkOnlyIn(f.uuidOf(*dropped), dropSector);
        f.checkOnlyIn(f.uuidOf(source), world::SectorCoord(0, 0));
    }

    TEST_CASE("VK-1846: a duplicate joins its source's sector, not the one at the origin")
    {
        WorldServiceFixture f("VertexForge_VK1846_Duplicate");
        f.createWorld();
        const auto source = f.createEntity("Source", dropPosition);
        events::scene::DuplicateEntityCommand duplicate;
        duplicate.entity = source;
        const auto copy = events::EventDispatcher::instance().execute(duplicate);
        REQUIRE(copy.isValid());
        f.updateFrames(1);

        f.checkOnlyIn(f.uuidOf(copy), dropSector);
    }

    TEST_CASE("VK-1846: entities that are not spatial scene roots get no sector")
    {
        WorldServiceFixture f("VertexForge_VK1846_Excluded");
        f.createWorld();
        const std::string json = f.jsonAt(dropPosition);
        auto& registry = scene::EntityRegistry::getRegistry();

        const auto parent = f.createEntity("Parent", dropPosition);
        const uint64_t child = f.uuidOf(f.instantiate(json, parent));

        const auto prefabPreview = f.instantiate(json);
        registry.emplace<components::PreviewSandboxTagComponent>(services::internal::fromHandle(prefabPreview));
        const auto uiPreview = f.instantiate(json);
        registry.emplace<components::UIPreviewTagComponent>(services::internal::fromHandle(uiPreview));

        const auto alwaysLoaded = f.instantiate(json);
        components::StreamingPolicyComponent policy;
        policy.spatiallyLoaded = false;
        registry.emplace_or_replace<components::StreamingPolicyComponent>(
            services::internal::fromHandle(alwaysLoaded), policy);

        f.updateFrames(3);
        f.checkOnlyIn(f.uuidOf(parent), dropSector);
        CHECK(f.listings(child).empty()); // saved inside its parent
        CHECK(f.listings(f.uuidOf(prefabPreview)).empty());
        CHECK(f.listings(f.uuidOf(uiPreview)).empty());
        CHECK(f.listings(f.uuidOf(alwaysLoaded)).empty());
    }

    TEST_CASE("VK-1846: dropping into a sector that is not loaded keeps what its file holds")
    {
        WorldServiceFixture f("VertexForge_VK1846_Unloaded");
        f.createWorld();
        const auto old = f.createEntity("Old", dropPosition);
        const uint64_t oldUUID = f.uuidOf(old);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({old});
        REQUIRE_FALSE(f.alive(oldUUID));
        REQUIRE(f.worldService.getSectorManager().getSector(dropSector)->state == world::SectorState::Unloaded);

        const uint64_t added = f.uuidOf(f.createEntity("New", dropPosition));

        // A save before the sector has loaded must not touch its file.
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{oldUUID});

        REQUIRE(f.updateUntil([&] { return f.assigned(added); }));
        CHECK(f.alive(oldUUID));
        f.checkOnlyIn(added, dropSector);
        f.checkOnlyIn(oldUUID, dropSector);

        REQUIRE(f.worldService.saveWorld({}));
        std::vector<uint64_t> both{oldUUID, added};
        std::sort(both.begin(), both.end());
        CHECK(f.savedUUIDs(dropSector) == both);
    }

    TEST_CASE("VK-1846: moving an entity into a sector that is not loaded keeps what its file holds")
    {
        WorldServiceFixture f("VertexForge_VK1846_Move");
        f.createWorld();
        const auto old = f.createEntity("Old", dropPosition);
        const uint64_t oldUUID = f.uuidOf(old);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({old});

        const auto mover = f.createEntity("Mover", glm::vec3(10.0f, 0.0f, 10.0f));
        const uint64_t moverUUID = f.uuidOf(mover);
        f.updateFrames(1);
        f.checkOnlyIn(moverUUID, world::SectorCoord(0, 0));

        f.moveTo(mover, dropPosition);
        CHECK(f.listings(moverUUID).empty());
        CHECK_FALSE(f.worldService.getSectorManager().getSector(dropSector)->dirty);
        REQUIRE(f.updateUntil([&] { return f.assigned(moverUUID); }));
        f.checkOnlyIn(moverUUID, dropSector);
        f.checkOnlyIn(oldUUID, dropSector);
    }

    TEST_CASE("VK-1846: an unsaved entity survives Play and keeps its sector after Stop")
    {
        WorldServiceFixture f("VertexForge_VK1846_Play");
        f.createWorld();
        const std::string json = f.jsonAt(dropPosition);
        REQUIRE(f.worldService.saveWorld({}));
        const uint64_t unsaved = f.uuidOf(f.instantiate(json));
        f.updateFrames(1);
        const uint64_t stillQueued = f.uuidOf(f.instantiate(json));

        f.setMode(EditorMode::Edit, EditorMode::Play);
        CHECK(f.alive(unsaved)); // no file holds it, so destroying it would lose it for the session
        const uint64_t spawned = f.uuidOf(f.instantiate(json)); // gameplay

        // Stop: the mode change, then the snapshot restore clears the scene and loads the world again.
        // The entities are left alive here; the restore re-creates them with the same UUIDs.
        f.setMode(EditorMode::Play, EditorMode::Edit);
        events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});
        REQUIRE(f.worldService.loadWorld(f.worldPath()));
        REQUIRE(f.updateUntil([&] { return f.assigned(unsaved) && f.assigned(stillQueued); }));

        f.checkOnlyIn(unsaved, dropSector);
        f.checkOnlyIn(stillQueued, dropSector);
        CHECK(f.listings(spawned).empty());
    }

    TEST_CASE("VK-1889: a world change during Play does not lose the edited world's unsaved entities")
    {
        WorldServiceFixture f("VertexForge_VK1889_Play");
        f.createWorld();
        const std::string json = f.jsonAt(dropPosition);
        REQUIRE(f.worldService.saveWorld({}));
        const std::string other = f.writeOtherWorld();
        const uint64_t unsaved = f.uuidOf(f.instantiate(json));
        f.updateFrames(1);
        const uint64_t stillQueued = f.uuidOf(f.instantiate(json));

        f.setMode(EditorMode::Edit, EditorMode::Play);
        SUBCASE("a script loads a scene with another world") { f.switchScene(other); }
        SUBCASE("a script loads the same scene again") { f.switchScene(f.worldPath()); }
        SUBCASE("a script loads a scene without a world") { f.switchScene(); }
        SUBCASE("Clear World in the World Sectors window") { f.worldService.clearWorld(); }
        f.updateFrames(2);
        f.setMode(EditorMode::Play, EditorMode::Edit);
        f.switchScene(f.worldPath()); // the snapshot restore

        REQUIRE(f.updateUntil([&] { return f.assigned(unsaved) && f.assigned(stillQueued); }));
        f.checkOnlyIn(unsaved, dropSector);
        f.checkOnlyIn(stillQueued, dropSector);
        REQUIRE(f.worldService.saveWorld({}));
        std::vector<uint64_t> both{unsaved, stillQueued};
        std::sort(both.begin(), both.end());
        CHECK(f.savedUUIDs(dropSector) == both);
    }

    TEST_CASE("VK-1889: unsaved entities survive a second Play too, and stay with their own world")
    {
        WorldServiceFixture f("VertexForge_VK1889_Twice");
        f.createWorld();
        const std::string json = f.jsonAt(dropPosition);
        const std::string other = f.writeOtherWorld();
        const uint64_t unsaved = f.uuidOf(f.instantiate(json));
        f.updateFrames(1);

        for (int play = 0; play < 2; ++play) // the second one starts before the queue was drained
        {
            f.setMode(EditorMode::Edit, EditorMode::Play);
            f.switchScene(other);
            f.setMode(EditorMode::Play, EditorMode::Edit);
            f.switchScene(f.worldPath());
        }
        REQUIRE(f.updateUntil([&] { return f.assigned(unsaved); }));
        f.checkOnlyIn(unsaved, dropSector);

        // The user opens another scene: this entity means nothing to its world.
        f.switchScene(other);
        f.updateFrames(5);
        CHECK(f.listings(unsaved).empty());
    }

    TEST_CASE("VK-1846: a deleted entity leaves its sector's file, an unloaded one does not")
    {
        WorldServiceFixture f("VertexForge_VK1846_Delete");
        f.createWorld();
        const auto kept = f.createEntity("Kept", dropPosition);
        const auto removed = f.createEntity("Removed", dropPosition);
        const uint64_t keptUUID = f.uuidOf(kept);
        const uint64_t removedUUID = f.uuidOf(removed);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        REQUIRE(f.savedUUIDs(dropSector).size() == 2);

        REQUIRE(f.deleteEntity(removed));
        CHECK(f.listings(removedUUID).empty());
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{keptUUID});

        // The sector loader announces the entities it destroys as deleted too.
        REQUIRE(f.worldService.unloadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return !f.alive(keptUUID); }));
        CHECK_FALSE(f.worldService.getSectorManager().getSector(dropSector)->dirty);
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{keptUUID});
    }

    TEST_CASE("VK-1846: Save World leaves the file of a dirty sector alone once it is unloaded")
    {
        WorldServiceFixture f("VertexForge_VK1846_DirtyUnload");
        f.createWorld();
        const uint64_t saved = f.uuidOf(f.createEntity("Saved", dropPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));

        const uint64_t unsaved = f.uuidOf(f.createEntity("Unsaved", dropPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.getSectorManager().getSector(dropSector)->dirty);
        REQUIRE(f.worldService.unloadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return !f.alive(saved) && !f.alive(unsaved); }));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector) == std::vector<uint64_t>{saved});
    }

    TEST_CASE("VK-1846: nothing is queued outside World mode")
    {
        WorldServiceFixture f("VertexForge_VK1846_Flat");
        const uint64_t before = f.uuidOf(f.instantiate(f.jsonAt(dropPosition)));
        f.updateFrames(2);
        CHECK(f.listings(before).empty());

        // Creating the world assigns what the scene already holds, once.
        f.createWorld();
        f.updateFrames(2);
        f.checkOnlyIn(before, dropSector);
    }

    TEST_CASE("VK-1865: a world that opens after Play was announced streams around the camera")
    {
        WorldServiceFixture f("VertexForge_VK1865_Late");
        f.createWorld();
        const auto saved = f.createEntity("Saved", dropPosition);
        const uint64_t uuid = f.uuidOf(saved);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));

        // The Runtime's order: no world is open yet when Play is announced.
        f.worldService.clearWorld();
        REQUIRE(f.deleteEntity(saved));
        f.setMode(EditorMode::Edit, EditorMode::Play);
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        // Camera at the origin; the sector's centre (150, 250) is 2.9 sectors away, inside the
        // default load radius of 4. Nothing asks for the sector explicitly.
        REQUIRE(f.updateUntil([&] { return f.alive(uuid) && f.stateOf(dropSector) == world::SectorState::Loaded; }));
        f.checkOnlyIn(uuid, dropSector);
        CHECK_FALSE(f.dirty(dropSector));
    }

    TEST_CASE("VK-1865: a Stop with no world open ends Play for the next world")
    {
        WorldServiceFixture f("VertexForge_VK1865_FlatStop");
        f.createWorld();
        const uint64_t uuid = f.uuidOf(f.createEntity("Saved", dropPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));

        f.setMode(EditorMode::Edit, EditorMode::Play);
        REQUIRE_FALSE(f.alive(uuid)); // Play entry destroys what the file holds
        // A script loads a scene without a world, then the user stops.
        events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});
        f.setMode(EditorMode::Play, EditorMode::Edit);

        // Edit mode does not stream here (editModeStreaming is off).
        REQUIRE(f.worldService.loadWorld(f.worldPath()));
        f.updateFrames(20);
        CHECK(f.stateOf(dropSector) == world::SectorState::Unloaded);
        CHECK_FALSE(f.alive(uuid));
    }

    TEST_CASE("VK-1866: a root alive before its sector loads is mapped, and its moves are saved")
    {
        WorldServiceFixture f("VertexForge_VK1866_Adopt");
        f.createWorld();
        const auto entity = f.createEntity("Live", dropPosition);
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({}); // the entity stays alive
        REQUIRE_FALSE(f.assigned(uuid));

        REQUIRE(f.worldService.loadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return f.stateOf(dropSector) == world::SectorState::Loaded; }));
        f.checkOnlyIn(uuid, dropSector);
        CHECK_FALSE(f.dirty(dropSector)); // loading edits nothing

        // Within the sector: marked for save, and the file gets the new position.
        f.moveTo(entity, glm::vec3(160.0f, 0.0f, 260.0f));
        CHECK(f.dirty(dropSector));
        REQUIRE(f.worldService.saveWorld({}));
        std::vector<nlohmann::json> saved;
        REQUIRE(world::WorldSectorSerialization::loadSector(
            f.worldService.getSectorManager().getSector(dropSector)->filePath, saved));
        REQUIRE(saved.size() == 1);
        CHECK(saved[0].at("transform").at("position").at(0).get<float>() == doctest::Approx(160.0f));
        CHECK(saved[0].at("transform").at("position").at(2).get<float>() == doctest::Approx(260.0f));

        // Across sectors: migrated.
        f.moveTo(entity, glm::vec3(10.0f, 0.0f, 10.0f));
        f.checkOnlyIn(uuid, world::SectorCoord(0, 0));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector).empty());
        CHECK(f.savedUUIDs(world::SectorCoord(0, 0)) == std::vector<uint64_t>{uuid});
    }

    TEST_CASE("VK-1866: a root moved before its sector loads leaves that sector's file")
    {
        WorldServiceFixture f("VertexForge_VK1866_Moved");
        f.createWorld();
        const world::SectorCoord origin(0, 0);
        const auto mover = f.createEntity("Mover", dropPosition);
        const uint64_t moverUUID = f.uuidOf(mover);
        std::vector<uint64_t> expected{moverUUID};
        std::vector<services::EntityHandle> unloaded;

        SUBCASE("the new sector has no file yet") {}
        SUBCASE("the new sector's file is not in memory: it is loaded first and keeps what it holds")
        {
            const auto other = f.createEntity("Other", glm::vec3(10.0f, 0.0f, 10.0f));
            expected.push_back(f.uuidOf(other));
            unloaded.push_back(other);
        }
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld(unloaded);

        f.moveTo(mover, glm::vec3(20.0f, 0.0f, 20.0f)); // no sector knows the entity yet
        REQUIRE_FALSE(f.assigned(moverUUID));
        REQUIRE(f.worldService.loadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return f.assigned(moverUUID); }));
        f.checkOnlyIn(moverUUID, origin);
        CHECK(f.dirty(dropSector));

        REQUIRE(f.updateUntil([&] { return f.stateOf(origin) == world::SectorState::Loaded; }));
        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector).empty());
        std::sort(expected.begin(), expected.end());
        CHECK(f.savedUUIDs(origin) == expected);
    }

    TEST_CASE("VK-1866: an always-loaded live root is not mapped, and Save World drops it from the file")
    {
        WorldServiceFixture f("VertexForge_VK1866_AlwaysLoaded");
        f.createWorld();
        const auto entity = f.createEntity("Pinned", dropPosition);
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.reopenWorld({});
        components::StreamingPolicyComponent policy;
        policy.spatiallyLoaded = false;
        scene::EntityRegistry::getRegistry().emplace_or_replace<components::StreamingPolicyComponent>(
            services::internal::fromHandle(entity), policy);

        REQUIRE(f.worldService.loadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return f.stateOf(dropSector) == world::SectorState::Loaded; }));
        CHECK_FALSE(f.assigned(uuid));
        CHECK(f.listings(uuid).size() == 1);

        REQUIRE(f.worldService.saveWorld({}));
        CHECK(f.savedUUIDs(dropSector).empty());
        CHECK(f.alive(uuid));
    }

    TEST_CASE("VK-1866: gameplay maps and moves entities without dirtying a sector")
    {
        WorldServiceFixture f("VertexForge_VK1866_Gameplay");
        f.createWorld();
        const world::SectorCoord origin(0, 0);
        const glm::vec3 originPosition(10.0f, 0.0f, 10.0f);
        const auto entity = f.createEntity("Live", dropPosition);
        const uint64_t uuid = f.uuidOf(entity);
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        f.worldService.clearWorld();
        f.setMode(EditorMode::Edit, EditorMode::Play);
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        SUBCASE("alive where its file has it, then moved")
        {
            REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
            f.checkOnlyIn(uuid, dropSector);
            f.moveTo(entity, glm::vec3(160.0f, 0.0f, 260.0f));
            CHECK_FALSE(f.dirty(dropSector));
            f.moveTo(entity, originPosition);
        }
        SUBCASE("moved before its sector streams in")
        {
            f.moveTo(entity, originPosition);
            REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
        }
        f.checkOnlyIn(uuid, origin);
        CHECK_FALSE(f.dirty(dropSector));
        CHECK_FALSE(f.dirty(origin));
    }

    TEST_CASE("VK-1866: loading a sector's entities keeps the dirty flag of its unsaved data layer")
    {
        WorldServiceFixture f("VertexForge_VK1866_Layer");
        f.createWorld();
        const uint64_t uuid = f.uuidOf(f.createEntity("Saved", dropPosition));
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld({}));
        REQUIRE_FALSE(f.dirty(dropSector));

        events::world::SetSectorDataLayerCommand layer;
        layer.coord = dropSector;
        layer.layerName = "fog";
        layer.data = {1, 2, 3};
        REQUIRE(events::EventDispatcher::instance().execute(layer));
        REQUIRE(f.worldService.unloadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return !f.alive(uuid); }));

        REQUIRE(f.worldService.loadSector(0, dropSector));
        REQUIRE(f.updateUntil([&] { return f.alive(uuid) && f.stateOf(dropSector) == world::SectorState::Loaded; }));
        CHECK(f.dirty(dropSector)); // the file still lacks the layer
    }
}
