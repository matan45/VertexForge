#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include <animation/AnimationDataCache.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/SocketAttachmentUpdater.hpp>
#include <scene/EntityReference.hpp>
#include <undo/EntityIdRemap.hpp>
#include <undo/McpUndoCommands.hpp>

#include <algorithm>
#include <unordered_map>

// VK-1963, VK-1962: a monitor showed the camera of another gate while the sector of its own one was not loaded. With the
// real streaming.

using namespace world_test;

namespace
{
    struct GateFixture : InspectionFixture
    {
        using InspectionFixture::InspectionFixture;

        // A gate with a camera below it, which goes with its sector.
        services::EntityHandle addGate(const std::string& name, const glm::vec3& position)
        {
            const auto camera = createEntity("Cam", glm::vec3(0.0f), createEntity(name, position));
            registry().emplace<components::CameraComponent>(raw(camera));
            return camera;
        }

        services::EntityHandle addPinned(const std::string& name)
        {
            const auto entity = createEntity(name, homePosition);
            setSpatiallyLoaded(entity, false);
            return entity;
        }

        void unloadAndWait(const world::SectorCoord& coord, uint64_t uuid)
        {
            REQUIRE(worldService.unloadSector(0, coord));
            REQUIRE(updateUntil([uuid] { return !alive(uuid); }));
        }

        static void updateSockets()
        {
            const std::unordered_map<entt::entity, std::unique_ptr<animation::AnimationLayerStack>> animators;
            animation::AnimationDataCache dataCache;
            animation::SocketAttachmentUpdater(animators, dataCache).update();
        }
    };
}

TEST_SUITE("WorldEntityReferences")
{
    TEST_CASE("VK-1963: a reference into an unloaded sector waits for it, and names nobody else meanwhile")
    {
        GateFixture f("VertexForge_VK1963_WorldReference");
        f.createWorld();
        const uint64_t cam = f.uuidOf(f.addGate("GateA", homePosition));
        const uint64_t otherCam = f.uuidOf(f.addGate("GateB", originPosition));
        const auto monitor = f.raw(f.addPinned("Monitor"));
        auto& texture = f.registry().emplace<components::RenderTextureComponent>(monitor);
        texture.sourceCamera = scene::EntityRegistry::findByUUID(cam);
        texture.sourceCameraUUID = cam;
        texture.sourceCameraName = "Cam";
        const auto lamp = f.raw(f.addPinned("Lamp"));
        auto& socket = f.registry().emplace<components::SocketAttachmentComponent>(lamp);
        socket.parentEntity = texture.sourceCamera;
        socket.parentEntityUUID = cam;
        socket.parentEntityName = "Cam";
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());

        f.unloadAndWait(home, cam);
        // The sector of the other gate comes in. Every load looks the references up.
        f.unloadAndWait(origin, otherCam);
        REQUIRE(f.loadAndWait(origin));
        REQUIRE(f.alive(otherCam));
        CHECK((f.registry().get<components::RenderTextureComponent>(monitor).sourceCamera == entt::null));
        CHECK(f.registry().get<components::RenderTextureComponent>(monitor).sourceCameraUUID == cam);
        f.registry().get<components::SocketAttachmentComponent>(lamp).needsParentResolution = true;
        f.updateSockets();
        CHECK_FALSE(f.registry().valid(f.registry().get<components::SocketAttachmentComponent>(lamp).parentEntity));
        CHECK(f.registry().get<components::SocketAttachmentComponent>(lamp).parentEntityUUID == cam);

        REQUIRE(f.loadAndWait(home));
        const entt::entity back = scene::EntityRegistry::findByUUID(cam);
        REQUIRE(f.registry().valid(back));
        CHECK(f.registry().get<components::RenderTextureComponent>(monitor).sourceCamera == back);
        f.updateSockets();
        CHECK(f.registry().get<components::SocketAttachmentComponent>(lamp).parentEntity == back);
    }

    TEST_CASE("VK-1963: in a world the undo of a delete gives a monitor its camera back")
    {
        bool savedBetween = false;
        SUBCASE("at once") {}
        SUBCASE("after a save") { savedBetween = true; }

        GateFixture f("VertexForge_VK1963_WorldUndo");
        mcp::undo::EntityIdRemap::instance().clear();
        f.createWorld();
        f.addGate("GateB", originPosition);
        const auto camera = f.addGate("GateA", homePosition);
        const uint64_t cam = f.uuidOf(camera);
        const auto gate = services::internal::toHandle(scene::Entity(f.raw(camera)).getParent().getHandle());
        const uint64_t gateId = f.uuidOf(gate);
        const auto monitor = f.raw(f.addPinned("Monitor"));
        auto& texture = f.registry().emplace<components::RenderTextureComponent>(monitor);
        texture.sourceCamera = f.raw(camera);
        texture.sourceCameraUUID = cam;
        texture.sourceCameraName = "Cam";
        f.updateFrames(1);
        REQUIRE(f.worldService.saveWorld());

        using mcp::undo::EntityLifetimeUndo;
        const auto entry = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, gate);
        entry->execute();
        f.updateFrames(1);
        if (savedBetween)
        {
            REQUIRE(f.worldService.saveWorld());
            CHECK(f.savedUUIDs(home).empty());
        }
        entry->undo();
        const auto shown = [&] { return f.registry().get<components::RenderTextureComponent>(monitor).sourceCamera; };
        REQUIRE(f.alive(cam));
        CHECK(shown() == scene::EntityRegistry::findByUUID(cam));

        // Its sector has it once, and brings it back.
        f.updateFrames(2);
        f.checkOnlyIn(gateId, home);
        REQUIRE(f.worldService.saveWorld());
        CHECK(f.savedUUIDs(home) == Uuids{gateId});
        f.unloadAndWait(home, cam);
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.alive(cam));
        CHECK(shown() == scene::EntityRegistry::findByUUID(cam));
        mcp::undo::EntityIdRemap::instance().clear();
    }

    // The undo gives the entity its old uuid back, which the world service has noted as deleted by then.
    TEST_CASE("VK-1963: an entity that an undo brought back is saved, in one file and as it was")
    {
        bool pinned = false;       // always loaded, with an old copy in the file of the sector it came from
        bool unloaded = false;     // the sector whose file has it is not in memory
        bool savedBetween = false; // between the delete and the undo
        bool atOnce = false;       // the last save comes before the next frame
        SUBCASE("delete, undo, save") {}
        SUBCASE("delete, undo, save at once") { atOnce = true; }
        SUBCASE("delete, save, undo, save") { savedBetween = true; }
        SUBCASE("delete, save, undo, save at once") { savedBetween = atOnce = true; }
        SUBCASE("its sector is unloaded: delete, undo, save") { unloaded = true; }
        SUBCASE("its sector is unloaded: delete, undo, save at once") { unloaded = atOnce = true; }
        SUBCASE("its sector is unloaded: delete, save, undo, save") { unloaded = savedBetween = true; }
        SUBCASE("its sector is unloaded: delete, save, undo, save at once") { unloaded = savedBetween = atOnce = true; }
        SUBCASE("an old copy: delete, undo, save") { pinned = unloaded = true; }
        SUBCASE("an old copy: delete, undo, save at once") { pinned = unloaded = atOnce = true; }
        SUBCASE("an old copy: delete, save, undo, save") { pinned = unloaded = savedBetween = true; }
        SUBCASE("an old copy: delete, save, undo, save at once")
        {
            pinned = unloaded = savedBetween = atOnce = true;
        }

        OwnershipFixture f("VertexForge_VK1963_UndoSaved");
        mcp::undo::EntityIdRemap::instance().clear();
        f.createWorld();
        const auto rock = f.createEntity("Rock", originPosition);
        const uint64_t rockId = f.uuidOf(rock);
        const uint64_t moss = f.uuidOf(f.createEntity("Moss", glm::vec3(0.0f), rock));
        const uint64_t pebble = f.uuidOf(f.createEntity("Pebble", originPosition));
        REQUIRE(f.save());

        if (pinned)
            f.setSpatiallyLoaded(rock, false);
        f.moveTo(rock, glm::vec3(60.0f, 0.0f, 50.0f)); // an edit that the file does not have
        f.updateFrames(1);
        const auto unloadOrigin = [&]
        {
            REQUIRE(f.worldService.unloadSector(0, origin));
            REQUIRE(f.updateUntil([&] { return !f.alive(pebble); }));
        };
        if (pinned)
            unloadOrigin();

        using mcp::undo::EntityLifetimeUndo;
        const auto entry = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, rock);
        entry->execute();
        f.updateFrames(1);
        if (savedBetween)
            REQUIRE(f.save());
        if (unloaded && !pinned)
            unloadOrigin();
        REQUIRE_FALSE(f.alive(rockId));

        entry->undo();
        REQUIRE(f.alive(rockId));
        REQUIRE(f.alive(moss));
        if (!atOnce)
            REQUIRE(f.updateUntil([&] { return f.fileStatus().waitingEntities == 0 && !f.isLoading(); }));
        REQUIRE(f.save());

        const auto countIn = [rockId](const Uuids& uuids) { return std::ranges::count(uuids, rockId); };
        for (int session = 0; session < 2; ++session)
        {
            CAPTURE(session);
            f.reopen();
            if (!f.isLoaded(origin))
                REQUIRE(f.loadAndWait(origin));
            CHECK(f.liveRoots() == sorted({rockId, pebble}));
            CHECK(f.alive(moss));
            CHECK(f.positionX(rockId) == doctest::Approx(60.0f));
            REQUIRE(f.save());
            CHECK(countIn(f.savedRoots()) + countIn(f.savedUUIDs(origin)) == 1);
            CHECK(f.staleCopiesInWorldFile() == 0);
        }
        mcp::undo::EntityIdRemap::instance().clear();
    }
}
