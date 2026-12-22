#include <doctest.h>

#include "test_world_service_fixture.hpp"

// VK-1846: every root entity created in World mode gets a sector: a prefab, a paste, an undo and a
// duplicate as much as Create Entity. The assignment waits for WorldSectorServiceImpl::update(), so it
// sees the final position and the sandbox tags, and it loads a sector that has a file before it adds to
// it: Save World would otherwise replace that file with only the new entity.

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
}
