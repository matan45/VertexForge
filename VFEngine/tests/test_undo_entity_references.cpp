#include <doctest.h>

#include <impl/scene/ScenePersistenceService.hpp> // first: RenderTextureEvents.hpp has a services::events, which hides ::events

#include <animation/AnimationDataCache.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/SocketAttachmentUpdater.hpp>
#include <components/Components.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <impl/ai/BehaviorTreeInitialValues.hpp>
#include <impl/scene/EntityQueryService.hpp>
#include <impl/scene/EntityStateService.hpp>
#include <impl/scene/HierarchyService.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityReference.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/SceneSerialization.hpp>
#include <undo/EntityIdRemap.hpp>
#include <undo/McpUndoCommands.hpp>

#include <memory>
#include <string>
#include <unordered_map>

// VK-1963: the undo of a delete made the entities with new uuids, so what pointed at them from outside had only the name
// left to find them by. In a world, where a name is no answer, a monitor stayed blank. Now they get their uuids back.

namespace
{
    using components::RenderTextureComponent;
    using components::SocketAttachmentComponent;
    using mcp::undo::EntityLifetimeUndo;
    using services::internal::fromHandle;
    using services::internal::toHandle;

    // The real undo command over the real scene services.
    struct UndoScene
    {
        struct CleanStart
        {
            CleanStart()
            {
                events::EventDispatcher::instance().clear();
                mcp::undo::EntityIdRemap::instance().clear();
                scene::EntityRegistry::init(); // finds entities by uuid
            }
        } cleanStart;

        std::shared_ptr<scene::SceneGraphSystem> graph = std::make_shared<scene::SceneGraphSystem>();
        services::EntityStateService entityState{graph};
        services::HierarchyService hierarchy{graph};
        services::EntityQueryService entityQuery{graph};
        services::ScenePersistenceService persistence{graph, &entityState};
        entt::registry& registry = scene::EntityRegistry::getRegistry();

        UndoScene()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            entityState.registerEventHandlers(dispatcher);
            hierarchy.registerEventHandlers(dispatcher);
            entityQuery.registerEventHandlers(dispatcher);
            persistence.registerEventHandlers(dispatcher);
        }

        ~UndoScene()
        {
            events::EventDispatcher::instance().clear();
            mcp::undo::EntityIdRemap::instance().clear();
            graph->clearScene();
            registry.destroy(root());
        }

        entt::entity root() { return graph->GetRoot().getHandle(); }
        void openWorld() { registry.emplace_or_replace<components::WorldSectorComponent>(root()).worldFilePath = "Level.vfworld"; }

        entt::entity add(const std::string& name, entt::entity parent = entt::null)
        {
            scene::Entity entity(name);
            scene::Entity above(parent == entt::null ? root() : parent);
            graph->addChild(above, entity);
            return entity.getHandle();
        }

        entt::entity addCamera(const std::string& name, entt::entity parent = entt::null)
        {
            const entt::entity camera = add(name, parent);
            registry.emplace<components::CameraComponent>(camera);
            return camera;
        }

        uint64_t uuid(entt::entity entity) const { return scene::uuidOf(registry, entity); }
        static entt::entity find(uint64_t uuid) { return scene::EntityRegistry::findByUUID(uuid); }

        entt::entity addMonitor(const std::string& name, entt::entity camera, entt::entity parent = entt::null)
        {
            const entt::entity monitor = add(name, parent);
            registry.emplace<RenderTextureComponent>(monitor);
            pick(monitor, camera);
            return monitor;
        }

        void pick(entt::entity monitor, entt::entity camera)
        {
            auto& texture = registry.get<RenderTextureComponent>(monitor);
            texture.sourceCamera = camera;
            texture.sourceCameraUUID = uuid(camera);
            texture.sourceCameraName = scene::Entity(camera).getName();
        }

        entt::entity cameraOf(entt::entity monitor) { return registry.get<RenderTextureComponent>(monitor).sourceCamera; }

        // What the arrival of any other entity does, and the next frame.
        void lookUpReferences()
        {
            serialization::SceneSerialization::resolveRenderTextureSourceNames();
            updateSockets();
        }

        void updateSockets()
        {
            const std::unordered_map<entt::entity, std::unique_ptr<animation::AnimationLayerStack>> animators;
            animation::AnimationDataCache dataCache;
            animation::SocketAttachmentUpdater(animators, dataCache).update();
        }

        std::unique_ptr<EntityLifetimeUndo> remove(entt::entity entity)
        {
            auto entry = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, toHandle(entity));
            entry->execute();
            REQUIRE_FALSE(registry.valid(entity));
            return entry;
        }

        entt::entity instantiate(const std::string& json)
        {
            events::scene::InstantiateEntityFromJsonCommand command;
            command.jsonText = json;
            const auto created = events::EventDispatcher::instance().execute(command);
            REQUIRE(created.has_value());
            return fromHandle(*created);
        }

        std::string copy(entt::entity entity)
        {
            events::scene::CopyEntityToJsonQuery query;
            query.entity = toHandle(entity);
            return events::EventDispatcher::instance().query(query);
        }
    };
}

TEST_SUITE("UndoEntityReferences")
{
    TEST_CASE("VK-1963: an undone delete gives every reference from outside its target back")
    {
        bool world = false;
        bool lookedUp = false; // while the entities are gone
        SUBCASE("without a world") {}
        SUBCASE("without a world, looked up in between") { lookedUp = true; }
        SUBCASE("in a world") { world = true; }
        SUBCASE("in a world, looked up in between") { world = lookedUp = true; }

        UndoScene s;
        if (world)
            s.openWorld();

        // The same prefab as the one below, and higher up in the scene.
        const auto otherGate = s.add("Gate");
        const auto otherCam = s.addCamera("Cam", otherGate);
        const auto otherScreen = s.addMonitor("Screen", otherCam, otherGate);

        const auto gate = s.add("Gate");
        const auto cam = s.addCamera("Cam", gate);
        const auto screen = s.addMonitor("Screen", cam, gate);
        const uint64_t gateId = s.uuid(gate);
        const uint64_t camId = s.uuid(cam);
        const uint64_t screenId = s.uuid(screen);

        const auto monitor = s.addMonitor("Monitor", cam);
        const auto hud = s.add("Hud");
        auto& image = s.registry.emplace<components::UIImageComponent>(hud);
        image.renderTextureSource = screen;
        image.renderTextureSourceUUID = screenId;
        image.renderTextureSourceName = "Screen";
        auto& billboard = s.registry.emplace<components::BillboardComponent>(hud);
        billboard.renderTextureSource = screen;
        billboard.renderTextureSourceUUID = screenId;
        billboard.renderTextureSourceName = "Screen";
        s.registry.emplace<components::MaterialComponent>(hud).renderTextureSlotBindings["albedo"] =
            {"Screen", screen, screenId};
        const auto lamp = s.add("Lamp");
        auto& socket = s.registry.emplace<SocketAttachmentComponent>(lamp);
        socket.parentEntity = gate;
        socket.parentEntityUUID = gateId;
        socket.parentEntityName = "Gate";
        const behaviortree::BlackboardEntityRef target{gateId, "Gate"};

        const auto entry = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Deleted, toHandle(gate));
        for (int round = 0; round < 3; ++round) // undo, redo, undo ...
        {
            CAPTURE(round);
            entry->execute();
            REQUIRE((s.find(gateId) == entt::null));
            if (lookedUp)
            {
                s.registry.get<SocketAttachmentComponent>(lamp).needsParentResolution = true;
                s.lookUpReferences();
                CHECK((s.cameraOf(monitor) == (world ? entt::entity{entt::null} : otherCam)));
                CHECK((s.registry.get<components::UIImageComponent>(hud).renderTextureSource ==
                       (world ? entt::entity{entt::null} : otherScreen)));
                CHECK((s.registry.get<SocketAttachmentComponent>(lamp).parentEntity ==
                       (world ? entt::entity{entt::null} : otherGate)));
            }

            entry->undo();
            const auto gateBack = s.find(gateId);
            const auto camBack = s.find(camId);
            const auto screenBack = s.find(screenId);
            REQUIRE(s.registry.valid(gateBack));
            REQUIRE(s.registry.valid(camBack));
            REQUIRE(s.registry.valid(screenBack));
            CHECK(scene::Entity(camBack).getParent().getHandle() == gateBack);

            CHECK(s.cameraOf(monitor) == camBack);
            CHECK(s.cameraOf(screenBack) == camBack);
            CHECK(s.registry.get<components::UIImageComponent>(hud).renderTextureSource == screenBack);
            CHECK(s.registry.get<components::BillboardComponent>(hud).renderTextureSource == screenBack);
            CHECK(s.registry.get<components::MaterialComponent>(hud).renderTextureSlotBindings.at("albedo").source ==
                  screenBack);
            s.updateSockets();
            CHECK(s.registry.get<SocketAttachmentComponent>(lamp).parentEntity == gateBack);
            CHECK(services::resolveBlackboardEntityRef(s.registry, hud, target) == toHandle(gateBack));
            CHECK(s.cameraOf(otherScreen) == otherCam);
        }
    }

    TEST_CASE("VK-1963: a monitor and its camera that are deleted one after the other are linked again")
    {
        bool cameraFirst = false;
        SUBCASE("the monitor first") {}
        SUBCASE("the camera first") { cameraFirst = true; }

        UndoScene s;
        s.openWorld();
        s.addCamera("Cam");
        const auto cam = s.addCamera("Cam");
        const uint64_t camId = s.uuid(cam);
        const auto monitor = s.addMonitor("Monitor", cam);
        const uint64_t monitorId = s.uuid(monitor);

        const auto first = s.remove(cameraFirst ? cam : monitor);
        const auto second = s.remove(cameraFirst ? monitor : cam);
        for (int round = 0; round < 2; ++round)
        {
            CAPTURE(round);
            second->undo();
            first->undo();
            REQUIRE(s.registry.valid(s.find(monitorId)));
            REQUIRE(s.registry.valid(s.find(camId)));
            CHECK(s.cameraOf(s.find(monitorId)) == s.find(camId));
            first->execute();
            second->execute();
        }
    }

    TEST_CASE("VK-1963: a camera that was picked between the delete and the undo stays")
    {
        UndoScene s;
        const auto cam = s.addCamera("Cam");
        const auto other = s.addCamera("Cam");
        const auto monitor = s.addMonitor("Monitor", cam);

        const auto entry = s.remove(cam);
        s.pick(monitor, other);
        entry->undo();
        CHECK(s.cameraOf(monitor) == other);
        CHECK(s.registry.get<RenderTextureComponent>(monitor).sourceCameraUUID == s.uuid(other));
    }

    TEST_CASE("VK-1963: the redo of a creation brings the same entity back")
    {
        UndoScene s;
        s.openWorld();
        const auto cam = s.addCamera("Cam");
        const uint64_t camId = s.uuid(cam);
        const auto entry = EntityLifetimeUndo::capture(EntityLifetimeUndo::Kind::Created, toHandle(cam));
        const auto monitor = s.addMonitor("Monitor", cam);

        entry->undo();
        REQUIRE((s.find(camId) == entt::null));
        entry->execute();
        REQUIRE(s.registry.valid(s.find(camId)));
        CHECK(s.cameraOf(monitor) == s.find(camId));
    }

    TEST_CASE("VK-1963: a living entity keeps its uuid, and a paste takes nobody's")
    {
        UndoScene s;
        s.openWorld();
        const auto gate = s.add("Gate");
        const auto cam = s.addCamera("Cam", gate);
        const uint64_t camId = s.uuid(cam);
        const uint64_t screenId = s.uuid(s.addMonitor("Screen", cam, gate));
        const auto monitor = s.addMonitor("Monitor", cam);
        const std::string copied = s.copy(gate);

        // Its sector is loaded again, with the version from before the delete.
        const auto entry = s.remove(gate);
        const auto fromFile = s.addCamera("Cam");
        s.registry.emplace_or_replace<components::UUIDComponent>(fromFile, camId);
        entry->undo();
        CHECK(s.find(camId) == fromFile);
        CHECK(s.cameraOf(monitor) == fromFile);
        const auto screen = s.find(screenId);
        REQUIRE(s.registry.valid(screen));
        CHECK(s.cameraOf(screen) != fromFile); // it came back with a camera of its own
        CHECK(scene::Entity(s.cameraOf(screen)).getParent() == scene::Entity(screen).getParent());

        scene::Entity unloaded(fromFile); // its sector goes again
        s.graph->removeEntity(unloaded);
        const auto pasted = s.instantiate(copied);
        CHECK((s.find(camId) == entt::null));
        s.lookUpReferences();
        CHECK((s.cameraOf(monitor) == entt::null));
        const auto parts = scene::Entity(pasted).getChildren();
        REQUIRE(parts.size() == 2);
        CHECK(s.cameraOf(parts[1].getHandle()) == parts[0].getHandle());
    }
}
