#include <doctest.h>

#include <impl/scene/ScenePersistenceService.hpp> // first: RenderTextureEvents.hpp has a services::events, which hides ::events

#include <animation/AnimationDataCache.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/SocketAttachmentUpdater.hpp>
#include <components/Components.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <impl/ai/BehaviorTreeInitialValues.hpp>
#include <impl/components/RenderTextureComponentService.hpp>
#include <impl/scene/HierarchyService.hpp>
#include <resource/AssetLifecycleHelpers.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityReference.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/BinarySceneSerialization.hpp>
#include <serialization/SceneSerialization.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// VK-1963: the camera of a copied security monitor was the original's, or whichever camera had the name first. References
// inside a copied group now point at the copies, and a name means the nearest entity with it.

namespace
{
    using components::CameraComponent;
    using components::RenderTextureComponent;
    using components::TransformComponent;
    using services::internal::fromHandle;
    using services::internal::toHandle;

    struct TestScene
    {
        std::shared_ptr<scene::SceneGraphSystem> graph = std::make_shared<scene::SceneGraphSystem>();
        services::HierarchyService hierarchy{graph};
        services::ScenePersistenceService persistence{graph, nullptr};
        entt::registry& registry = scene::EntityRegistry::getRegistry();

        TestScene()
        {
            scene::EntityRegistry::init(); // finds entities by uuid
            auto& dispatcher = events::EventDispatcher::instance(); // the unload of an additive scene deletes its entities
            dispatcher.registerCommandHandler<events::scene::DeleteEntityCommand>(
                [this](const events::scene::DeleteEntityCommand& command) { return hierarchy.deleteEntity(command.entity); });
            dispatcher.registerQueryHandler<events::scene::GetSelectedEntitiesQuery>(
                [](const events::scene::GetSelectedEntitiesQuery&) { return std::vector<services::EntityHandle>{}; });
        }
        ~TestScene()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.unregisterCommandHandler<events::scene::DeleteEntityCommand>();
            dispatcher.unregisterQueryHandler<events::scene::GetSelectedEntitiesQuery>();
            graph->clearScene();
        }

        entt::entity root() { return graph->GetRoot().getHandle(); }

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
            registry.emplace<CameraComponent>(camera);
            return camera;
        }

        entt::entity child(entt::entity parent, std::string_view name)
        {
            for (const scene::Entity& candidate : scene::Entity(parent).getChildren())
                if (candidate.getName() == name)
                    return candidate.getHandle();
            FAIL("no child named ", std::string(name));
            return entt::null;
        }

        uint64_t uuid(entt::entity entity) { return scene::uuidOf(registry, entity); }
        std::string name(entt::entity entity) { return registry.get<components::NameComponent>(entity).name; }

        void pointCamera(entt::entity screen, entt::entity camera)
        {
            auto& texture = registry.get_or_emplace<RenderTextureComponent>(screen);
            texture.sourceCamera = camera;
            texture.sourceCameraUUID = uuid(camera);
            texture.sourceCameraName = name(camera);
        }

        // Every kind of reference, all inside the group:
        // Kiosk -> Cam, Screen (seen from Cam), Hud (image, billboard and material of Screen), Hero, Weapon (on a socket
        // of Hero), Guard (its target is Kiosk).
        entt::entity buildKiosk()
        {
            const entt::entity kiosk = add("Kiosk");
            const entt::entity cam = addCamera("Cam", kiosk);
            const entt::entity screen = add("Screen", kiosk);
            pointCamera(screen, cam);

            const entt::entity hud = add("Hud", kiosk);
            auto& image = registry.emplace<components::UIImageComponent>(hud);
            image.renderTextureSource = screen;
            image.renderTextureSourceUUID = uuid(screen);
            image.renderTextureSourceName = "Screen";
            auto& billboard = registry.emplace<components::BillboardComponent>(hud);
            billboard.renderTextureSource = screen;
            billboard.renderTextureSourceUUID = uuid(screen);
            billboard.renderTextureSourceName = "Screen";
            registry.emplace<components::MaterialComponent>(hud).renderTextureSlotBindings["albedo"] =
                {"Screen", screen, uuid(screen)};

            const entt::entity hero = add("Hero", kiosk);
            const entt::entity weapon = add("Weapon", kiosk);
            auto& socket = registry.emplace<components::SocketAttachmentComponent>(weapon);
            socket.parentEntity = hero;
            socket.parentEntityUUID = uuid(hero);
            socket.parentEntityName = "Hero";
            socket.socketName = "hand";
            socket.cachedSocketIndex = 3;

            const entt::entity guard = add("Guard", kiosk);
            registry.emplace<components::BehaviorTreeComponent>(guard).initialValues = {
                {"target", behaviortree::BlackboardEntityRef{uuid(kiosk), "Kiosk"}}};
            return kiosk;
        }

        // Loads a scene file next to the open scene, and returns the entity that holds it.
        entt::entity loadAdditive(const std::filesystem::path& file, const std::string& sceneName)
        {
            REQUIRE(persistence.loadSceneAdditive(file.string(), sceneName));
            persistence.update();
            REQUIRE(persistence.isSceneLoaded(sceneName));
            return child(root(), sceneName);
        }

        // The updater looks up what a prefab file knows by name only.
        void updateSockets()
        {
            const std::unordered_map<entt::entity, std::unique_ptr<animation::AnimationLayerStack>> animators;
            animation::AnimationDataCache dataCache;
            animation::SocketAttachmentUpdater(animators, dataCache).update();
        }

        void checkLinkedToItself(entt::entity kiosk)
        {
            updateSockets();
            const entt::entity cam = child(kiosk, "Cam");
            const entt::entity screen = child(kiosk, "Screen");
            const entt::entity hud = child(kiosk, "Hud");
            const entt::entity hero = child(kiosk, "Hero");

            const auto& texture = registry.get<RenderTextureComponent>(screen);
            CHECK(texture.sourceCamera == cam);
            CHECK(texture.sourceCameraUUID == uuid(cam));
            CHECK(texture.sourceCameraName == "Cam");

            const auto& image = registry.get<components::UIImageComponent>(hud);
            CHECK(image.renderTextureSource == screen);
            CHECK(image.renderTextureSourceUUID == uuid(screen));
            const auto& billboard = registry.get<components::BillboardComponent>(hud);
            CHECK(billboard.renderTextureSource == screen);
            CHECK(billboard.renderTextureSourceUUID == uuid(screen));
            const auto& binding = registry.get<components::MaterialComponent>(hud).renderTextureSlotBindings.at("albedo");
            CHECK(binding.source == screen);
            CHECK(binding.sourceUUID == uuid(screen));

            const auto& socket = registry.get<components::SocketAttachmentComponent>(child(kiosk, "Weapon"));
            CHECK(socket.parentEntity == hero);
            CHECK(socket.parentEntityUUID == uuid(hero));
            CHECK(socket.socketName == "hand");
            CHECK(socket.cachedSocketIndex == -1);

            const auto& target = std::get<behaviortree::BlackboardEntityRef>(
                registry.get<components::BehaviorTreeComponent>(child(kiosk, "Guard")).initialValues.at(0).value);
            CHECK(target.uuid == uuid(kiosk));
            CHECK(target.name == name(kiosk));
        }
    };

    // A folder of its own: loading a scene looks at the other files in the scene's folder.
    struct TempFolder
    {
        std::filesystem::path path = std::filesystem::temp_directory_path() / "vf_entity_reference_tests";

        TempFolder() { std::filesystem::create_directories(path); }
        ~TempFolder()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    std::string readText(const std::filesystem::path& path)
    {
        std::ifstream file(path);
        REQUIRE(file.is_open());
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
}

TEST_SUITE("EntityReferences")
{
    TEST_CASE("VK-1963: a name means the nearest entity in the hierarchy")
    {
        TestScene s;
        const auto houseA = s.add("HouseA");
        const auto roomA = s.add("RoomA", houseA);
        const auto doorA = s.add("Door", houseA);
        const auto houseB = s.add("HouseB");
        const auto doorB = s.add("Door", houseB);
        const auto garden = s.add("Garden");

        const auto fromRoom = scene::findNearestNamed<>(s.registry, roomA, "Door");
        CHECK(fromRoom.entity == doorA);
        CHECK_FALSE(fromRoom.ambiguous);
        CHECK(scene::findNearestNamed<>(s.registry, houseB, "Door").entity == doorB);
        CHECK(scene::findNearestNamed<>(s.registry, roomA, "Door", doorA).entity == doorB);

        const auto fromGarden = scene::findNearestNamed<>(s.registry, garden, "Door");
        CHECK(fromGarden.entity == doorA); // of equally near ones the topmost
        CHECK(fromGarden.ambiguous);

        // One below the asking entity is nearer than one beside it.
        const auto own = s.add("Door", roomA);
        CHECK(scene::findNearestNamed<>(s.registry, roomA, "Door").entity == own);

        // Only those with the wanted component count.
        CHECK((scene::findNearestNamed<CameraComponent>(s.registry, roomA, "Door").entity == entt::null));
        s.registry.emplace<CameraComponent>(doorB);
        CHECK(scene::findNearestNamed<CameraComponent>(s.registry, roomA, "Door").entity == doorB);

        CHECK((scene::findNearestNamed<>(s.registry, roomA, "NoSuchDoor").entity == entt::null));
        CHECK((scene::findNearestNamed<>(s.registry, roomA, "").entity == entt::null));
    }

    TEST_CASE("VK-1963: the scene and an open prefab do not see each other's names")
    {
        TestScene s;
        const auto inScene = s.add("Door");
        const auto asking = s.add("Asking");

        scene::Entity window("Window"); // an open prefab has no parent
        const auto inWindow = s.add("Door", window.getHandle());
        const auto askingInWindow = s.add("AskingInWindow", window.getHandle());
        s.registry.emplace<components::PreviewSandboxTagComponent>(window.getHandle());

        const auto fromScene = scene::findNearestNamed<>(s.registry, asking, "Door");
        CHECK(fromScene.entity == inScene);
        CHECK_FALSE(fromScene.ambiguous);
        CHECK(scene::findNearestNamed<>(s.registry, askingInWindow, "Door").entity == inWindow);
        s.registry.destroy(inWindow);
        CHECK((scene::findNearestNamed<>(s.registry, askingInWindow, "Door").entity == entt::null));

        s.registry.destroy(askingInWindow);
        s.registry.destroy(window.getHandle());
    }

    TEST_CASE("VK-1963: a reference is found by uuid, then by its handle, then by name")
    {
        TestScene s;
        const auto house = s.add("House");
        const auto screen = s.add("Screen", house);
        const auto closeCam = s.addCamera("Cam", house);
        const auto farCam = s.addCamera("Cam");

        const auto resolve = [&s, screen](entt::entity& handle, uint64_t& uuid, std::string& name)
        {
            scene::resolveReference<CameraComponent, TransformComponent>(s.registry, screen, handle, uuid, name);
        };

        entt::entity handle = entt::null;
        uint64_t uuid = s.uuid(farCam);
        std::string name = "Renamed since";
        resolve(handle, uuid, name);
        CHECK(handle == farCam);
        CHECK(name == "Cam");

        // By name: the nearest, which gets its uuid.
        handle = entt::null;
        uuid = 0;
        resolve(handle, uuid, name);
        CHECK(handle == closeCam);
        CHECK(uuid == s.uuid(closeCam));

        // Nobody has the uuid, its entity may come later: the handle stays, and the uuid too.
        handle = farCam;
        uuid = 4242;
        resolve(handle, uuid, name);
        CHECK(handle == farCam);
        CHECK(uuid == 4242);

        // A dead handle is looked up again.
        const auto dead = s.addCamera("Dead");
        s.registry.destroy(dead);
        handle = dead;
        resolve(handle, uuid, name);
        CHECK(handle == closeCam);
        CHECK(uuid == 4242);

        // Two equally near ones: a guess, so no uuid.
        const auto twin = s.addCamera("Cam", house);
        handle = entt::null;
        uuid = 0;
        resolve(handle, uuid, name);
        CHECK(handle == closeCam);
        CHECK(uuid == 0);

        name = "NoSuchCam";
        handle = dead;
        resolve(handle, uuid, name);
        CHECK((handle == entt::null));
        CHECK(name == "NoSuchCam");
    }

    TEST_CASE("VK-1963: a target that is there is kept, also when another entity has its uuid too")
    {
        TestScene s;
        const auto screen = s.add("Screen");
        const auto own = s.addCamera("Cam");
        const auto other = s.addCamera("OtherCam");
        s.pointCamera(screen, own);
        const uint64_t id = s.uuid(own);
        s.registry.emplace_or_replace<components::UUIDComponent>(other, id);
        REQUIRE(scene::entityWithUUID(s.registry, id) == other);
        s.registry.get<components::NameComponent>(own).name = "Renamed";

        serialization::SceneSerialization::resolveRenderTextureSourceNames();
        const auto& texture = s.registry.get<RenderTextureComponent>(screen);
        CHECK(texture.sourceCamera == own);
        CHECK(texture.sourceCameraUUID == id);
        CHECK(texture.sourceCameraName == "Renamed");
    }

    TEST_CASE("VK-1963: in a world an entity that is not there is waited for, not replaced by its namesake")
    {
        TestScene s;
        const auto screen = s.add("Screen");
        const auto namesake = s.addCamera("Cam", screen);
        const auto gone = s.addCamera("Cam");
        const uint64_t id = s.uuid(gone);
        s.registry.destroy(gone);
        const auto resolve = [&s, screen](entt::entity handle, uint64_t uuid)
        {
            std::string name = "Cam";
            const uint64_t before = uuid;
            scene::resolveReference<CameraComponent, TransformComponent>(s.registry, screen, handle, uuid, name);
            CHECK((before == 0 || uuid == before));
            CHECK(name == "Cam");
            return handle;
        };
        const behaviortree::BlackboardEntityRef target{id, "Cam"};

        // Without a world it is gone for good.
        CHECK_FALSE(scene::hasWorld(s.registry));
        CHECK(resolve(gone, id) == namesake);
        CHECK(services::resolveBlackboardEntityRef(s.registry, screen, target) == toHandle(namesake));

        // A world that was closed leaves a tag without a path, and an additive scene has its own.
        s.registry.emplace_or_replace<components::WorldSectorComponent>(s.root());
        const auto container = s.add("Other level");
        s.registry.emplace<components::AdditiveSceneComponent>(container);
        s.registry.emplace<components::WorldSectorComponent>(container).worldFilePath = "Other.vfworld";
        CHECK_FALSE(scene::hasWorld(s.registry));
        CHECK(resolve(gone, id) == namesake);

        s.registry.get<components::WorldSectorComponent>(s.root()).worldFilePath = "Level.vfworld";
        CHECK(scene::hasWorld(s.registry));
        CHECK((resolve(gone, id) == entt::null));
        CHECK((resolve(namesake, id) == entt::null)); // a guess from before
        CHECK_FALSE(services::resolveBlackboardEntityRef(s.registry, screen, target).isValid());
        CHECK(resolve(entt::null, 0) == namesake); // a prefab file has names only

        const auto back = s.addCamera("Cam");
        s.registry.emplace_or_replace<components::UUIDComponent>(back, id);
        CHECK(resolve(entt::null, id) == back);
        CHECK(services::resolveBlackboardEntityRef(s.registry, screen, target) == toHandle(back));
    }

    TEST_CASE("VK-1963: a scene that is loaded next to the open one is linked to itself, and so is the open one")
    {
        TestScene s;
        const TempFolder folder;
        auto file = folder.path / "Level.vfScene";
        const auto watcher = s.add("Watcher");
        s.registry.emplace<components::BehaviorTreeComponent>(watcher).initialValues = {
            {"scene", behaviortree::BlackboardEntityRef{s.uuid(s.root()), s.name(s.root())}}};
        const uint64_t cam = s.uuid(s.child(s.buildKiosk(), "Cam"));
        REQUIRE(serialization::SceneSerialization::saveScene(*s.graph, file.string()));

        SUBCASE("JSON") {}
        SUBCASE("binary, as in an exported game")
        {
            const auto binary = folder.path / "LevelBinary.vfScene";
            REQUIRE(serialization::BinarySceneSerialization::convertJsonToBinary(file.string(), binary.string(), 0));
            file = binary;
        }

        // The same entities, as after "Save As": every uuid of the file is taken.
        REQUIRE(serialization::SceneSerialization::loadSceneInto(file.string(), *s.graph));
        const auto open = s.child(s.root(), "Kiosk");
        REQUIRE(s.uuid(s.child(open, "Cam")) == cam);

        const auto east = s.loadAdditive(file, "East");
        const auto west = s.loadAdditive(file, "West");
        for (const auto kiosk : {open, s.child(east, "Kiosk"), s.child(west, "Kiosk")})
            s.checkLinkedToItself(kiosk);
        const auto eastCam = s.child(s.child(east, "Kiosk"), "Cam");
        const auto westCam = s.child(s.child(west, "Kiosk"), "Cam");
        CHECK(s.uuid(eastCam) != cam);
        CHECK(s.uuid(westCam) != cam);
        CHECK(s.uuid(eastCam) != s.uuid(westCam));
        CHECK(scene::entityWithUUID(s.registry, cam) == s.child(open, "Cam"));

        // The root of the file became the entity that holds the scene.
        const auto& watched = std::get<behaviortree::BlackboardEntityRef>(
            s.registry.get<components::BehaviorTreeComponent>(s.child(east, "Watcher")).initialValues.at(0).value);
        CHECK(watched.uuid == s.uuid(east));

        REQUIRE(s.persistence.unloadAdditiveScene("East"));
        serialization::SceneSerialization::resolveRenderTextureSourceNames();
        CHECK(scene::entityWithUUID(s.registry, cam) == s.child(open, "Cam"));
        s.checkLinkedToItself(open);
        s.checkLinkedToItself(s.child(west, "Kiosk"));
    }

    TEST_CASE("VK-1963: an additive scene has the uuids of its file where no living entity has them, and in a world none")
    {
        TestScene s;
        const TempFolder folder;
        auto file = folder.path / "Annex.vfScene";
        const auto kiosk = s.buildKiosk();
        const uint64_t kioskUUID = s.uuid(kiosk);
        const uint64_t camUUID = s.uuid(s.child(kiosk, "Cam"));
        const uint64_t rootUUID = s.uuid(s.root());
        REQUIRE(serialization::SceneSerialization::saveScene(*s.graph, file.string()));
        bool world = false;
        SUBCASE("JSON") {}
        SUBCASE("JSON, in a world") { world = true; }
        SUBCASE("binary, as in an exported game")
        {
            const auto binary = folder.path / "AnnexBinary.vfScene";
            REQUIRE(serialization::BinarySceneSerialization::convertJsonToBinary(file.string(), binary.string(), 0));
            file = binary;
        }

        s.graph->clearScene();
        scene::Entity root(s.root());
        root.addOrReplaceComponent<components::UUIDComponent>(); // another scene is open
        if (world)
            root.addOrReplaceComponent<components::WorldSectorComponent>().worldFilePath = "Level.vfWorld";

        for (int visit = 0; visit < 2; ++visit) // a save slot finds the scripts again by these uuids
        {
            CAPTURE(visit);
            const auto east = s.loadAdditive(file, "East");
            const auto west = s.loadAdditive(file, "West");
            const auto eastKiosk = s.child(east, "Kiosk");
            const auto westKiosk = s.child(west, "Kiosk");
            CHECK((s.uuid(east) == rootUUID) == !world);
            CHECK((s.uuid(eastKiosk) == kioskUUID) == !world);
            CHECK((s.uuid(s.child(eastKiosk, "Cam")) == camUUID) == !world);
            CHECK(s.uuid(west) != rootUUID);
            CHECK(s.uuid(westKiosk) != kioskUUID);
            CHECK(s.uuid(s.child(westKiosk, "Cam")) != camUUID);
            for (const auto entity : {east, west, eastKiosk, westKiosk, s.child(eastKiosk, "Cam")})
                CHECK(scene::entityWithUUID(s.registry, s.uuid(entity)) == entity);
            s.checkLinkedToItself(eastKiosk);
            s.checkLinkedToItself(westKiosk);
            REQUIRE(s.persistence.unloadAdditiveScene("East"));
            REQUIRE(s.persistence.unloadAdditiveScene("West"));
        }
        root.removeComponent<components::WorldSectorComponent>();
    }

    TEST_CASE("VK-1962: an additive scene counts its assets, and gives them back")
    {
        TestScene s;
        const TempFolder folder;
        const auto file = folder.path / "Street.vfScene";
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        const events::ScopedSubscription release( // as AssetLifecycleServiceImpl does
            events::EventDispatcher::instance().subscribe<events::scene::EntityDeletedNotification>(
                [&lifecycle](const events::scene::EntityDeletedNotification& notification)
                { resource::releaseEntityAssets(scene::Entity(fromHandle(notification.entity)), lifecycle); }));
        const auto texture = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const auto count = [&] { return lifecycle.getAssetEntry(texture.getGUID()).refCount; };
        const auto sign = s.add("Sign", s.add("House"));
        s.registry.emplace<components::BillboardComponent>(sign).textureRef = texture;
        REQUIRE(serialization::SceneSerialization::saveScene(*s.graph, file.string()));

        // The open scene uses the texture too.
        resource::acquireEntityAssets(scene::Entity(sign), lifecycle);
        REQUIRE(count() == 1);

        const auto street = s.loadAdditive(file, "Street");
        CHECK(count() == 2);
        REQUIRE(s.persistence.unloadAdditiveScene("Street"));
        CHECK_FALSE(s.registry.valid(street));
        CHECK(count() == 1);

        // An edit there must not take the texture away from the open scene.
        const auto again = s.loadAdditive(file, "Street");
        const auto copy = s.child(s.child(again, "House"), "Sign");
        resource::editEntityAssets(scene::Entity(copy), lifecycle, [&]
        {
            s.registry.get<components::BillboardComponent>(copy).textureRef = {};
        });
        CHECK(count() == 1);
        REQUIRE(s.persistence.unloadAdditiveScene("Street"));
        CHECK(count() == 1);

        resource::releaseEntityAssets(scene::Entity(sign), lifecycle);
        CHECK(count() == 0);
    }

    TEST_CASE("VK-1963: a duplicate is linked to itself, and the original stays as it is")
    {
        TestScene s;
        const auto kiosk = s.buildKiosk();
        const auto outside = s.addCamera("Street");
        const auto portal = s.add("Portal", kiosk);
        s.pointCamera(portal, outside);

        const auto copy = fromHandle(s.hierarchy.duplicateEntity(toHandle(kiosk)));
        REQUIRE(s.registry.valid(copy));
        REQUIRE(copy != kiosk);
        CHECK(s.name(copy) == "Kiosk (Copy)"); // and its children keep their names, or child() fails
        s.checkLinkedToItself(copy);
        CHECK(s.registry.get<RenderTextureComponent>(s.child(copy, "Portal")).sourceCamera == outside);
        CHECK(s.registry.get<RenderTextureComponent>(s.child(kiosk, "Screen")).sourceCamera == s.child(kiosk, "Cam"));
        CHECK(s.registry.get<components::SocketAttachmentComponent>(s.child(kiosk, "Weapon")).parentEntity ==
              s.child(kiosk, "Hero"));
    }

    TEST_CASE("VK-1963: entities that are duplicated together are one group, alone they are not")
    {
        TestScene s;
        const auto cam = s.addCamera("Cam");
        const auto screen = s.add("Screen");
        s.pointCamera(screen, cam);

        // The screen comes first, before the copy of its camera exists. An entity that is gone is left out.
        const auto gone = s.add("Gone");
        s.registry.destroy(gone);
        const auto copies = s.hierarchy.duplicateEntities({toHandle(screen), toHandle(gone), toHandle(cam)});
        REQUIRE(copies.size() == 2);
        const auto& together = s.registry.get<RenderTextureComponent>(fromHandle(copies[0]));
        CHECK(together.sourceCamera == fromHandle(copies[1]));
        CHECK(together.sourceCameraUUID == s.uuid(fromHandle(copies[1])));
        CHECK(together.sourceCameraName == "Cam (Copy)");

        const auto alone = fromHandle(s.hierarchy.duplicateEntity(toHandle(screen)));
        CHECK(s.registry.get<RenderTextureComponent>(alone).sourceCamera == cam);
    }

    TEST_CASE("VK-1963: a copied UI image keeps neither the plugin texture nor a render texture that is gone")
    {
        TestScene s;
        const auto hud = s.add("Hud");
        const auto gone = s.add("Gone");
        auto& original = s.registry.emplace<components::UIImageComponent>(hud);
        original.externalTextureKey = "__plugintex_3__"; // VK-1488
        original.renderTextureSource = gone;
        s.registry.destroy(gone);

        const auto check = [&s](entt::entity copy)
        {
            REQUIRE(s.registry.valid(copy));
            const auto& image = s.registry.get<components::UIImageComponent>(copy);
            CHECK(image.externalTextureKey.empty());
            CHECK((image.renderTextureSource == entt::null));
        };
        check(fromHandle(s.hierarchy.duplicateEntity(toHandle(hud))));
        const auto pasted =
            s.persistence.instantiateEntityFromJson(s.persistence.copyEntityToJson(toHandle(hud)), std::nullopt);
        REQUIRE(pasted.has_value());
        check(fromHandle(*pasted));
        CHECK(s.registry.get<components::UIImageComponent>(hud).externalTextureKey == "__plugintex_3__");
    }

    TEST_CASE("VK-1963: a paste is linked to itself, also when the originals are gone")
    {
        TestScene s;
        const auto kiosk = s.buildKiosk();
        const auto outside = s.addCamera("Street");
        const auto portal = s.add("Portal", kiosk);
        s.pointCamera(portal, outside);
        s.addCamera("Street", kiosk); // nearer than the one that the portal shows
        const std::string copied = s.persistence.copyEntityToJson(toHandle(kiosk));

        const auto pasted = s.persistence.instantiateEntityFromJson(copied, std::nullopt);
        REQUIRE(pasted.has_value());
        REQUIRE(fromHandle(*pasted) != kiosk);
        s.checkLinkedToItself(fromHandle(*pasted));
        CHECK(s.registry.get<RenderTextureComponent>(s.child(fromHandle(*pasted), "Portal")).sourceCamera == outside);

        // What the undo of a delete does.
        scene::Entity original(kiosk);
        s.graph->removeEntity(original);
        const auto restored = s.persistence.instantiateEntityFromJson(copied, std::nullopt);
        REQUIRE(restored.has_value());
        s.checkLinkedToItself(fromHandle(*restored));
    }

    TEST_CASE("VK-1963: entities that are pasted together are one group")
    {
        TestScene s;
        const auto cam = s.addCamera("Cam");
        const auto screen = s.add("Screen");
        s.pointCamera(screen, cam);
        const std::vector<std::string> copied{s.persistence.copyEntityToJson(toHandle(screen)), "no json",
                                              s.persistence.copyEntityToJson(toHandle(cam))};

        const auto pasted = s.persistence.instantiateEntitiesFromJson(copied, std::nullopt);
        REQUIRE(pasted.size() == 2);
        CHECK(s.registry.get<RenderTextureComponent>(fromHandle(pasted[0])).sourceCamera == fromHandle(pasted[1]));
        CHECK(s.registry.get<RenderTextureComponent>(screen).sourceCamera == cam);
    }

    TEST_CASE("VK-1963: each instance of a prefab is linked to itself, and the file has names only")
    {
        TestScene s;
        const TempFolder folder;
        const auto file = folder.path / "Kiosk.vfPrefab";
        const auto kiosk = s.buildKiosk();
        REQUIRE(s.persistence.savePrefab(toHandle(kiosk), file.string()));
        const std::string text = readText(file);
        CHECK(text.find("\"Cam\"") != std::string::npos);
        CHECK(text.find("UUID") == std::string::npos);
        CHECK(text.find("uuid") == std::string::npos);
        CHECK(text.find("renderTextureSlotSourceIds") == std::string::npos);

        const auto first = s.persistence.loadPrefab(file.string(), std::nullopt);
        const auto second = s.persistence.loadPrefab(file.string(), std::nullopt);
        REQUIRE(first.has_value());
        REQUIRE(second.has_value());
        s.checkLinkedToItself(fromHandle(*first));
        s.checkLinkedToItself(fromHandle(*second));

        // The guard's target is the root, whose copy has another name.
        const auto copy = fromHandle(s.hierarchy.duplicateEntity(*second));
        s.checkLinkedToItself(copy);
    }

    TEST_CASE("VK-1963: of two cameras with one name the chosen one is kept, by an edit and by the scene file")
    {
        TestScene s;
        s.addCamera("Twin");
        const auto chosen = s.addCamera("Twin"); // not the one that the name would find
        const auto screen = s.add("Screen");
        s.registry.emplace<RenderTextureComponent>(screen);
        services::RenderTextureComponentService service(s.graph);

        const auto edit = [&service, screen](auto change)
        {
            auto data = service.getRenderTextureData(toHandle(screen));
            REQUIRE(data.has_value());
            change(*data);
            REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        };
        const auto component = [&s, screen]() -> const RenderTextureComponent&
        {
            return s.registry.get<RenderTextureComponent>(screen);
        };

        edit([chosen](auto& data)
        {
            data.sourceCamera = toHandle(chosen);
            data.sourceCameraName = "Twin";
        });
        CHECK(component().sourceCamera == chosen);
        CHECK(component().sourceCameraUUID == s.uuid(chosen));
        edit([](auto& data) { data.width = 640; });
        CHECK(component().sourceCamera == chosen);

        const TempFolder folder;
        const auto file = folder.path / "Twins.vfScene";
        const uint64_t chosenId = s.uuid(chosen);
        const uint64_t screenId = s.uuid(screen);
        REQUIRE(serialization::SceneSerialization::saveScene(*s.graph, file.string()));
        REQUIRE(serialization::SceneSerialization::loadSceneInto(file.string(), *s.graph));
        const auto loaded = scene::entityWithUUID(s.registry, screenId);
        REQUIRE(s.registry.valid(loaded));
        CHECK(s.uuid(s.registry.get<RenderTextureComponent>(loaded).sourceCamera) == chosenId);
    }

    TEST_CASE("VK-1963: an edit changes a reference only when it names another entity")
    {
        TestScene s;
        const auto screen = s.add("Screen");
        const auto cam = s.addCamera("Cam");
        const auto other = s.addCamera("Other");
        services::RenderTextureComponentService service(s.graph);
        auto& stored = s.registry.emplace<RenderTextureComponent>(screen);

        // The camera is in a sector that is not loaded.
        stored.sourceCameraUUID = 4242;
        stored.sourceCameraName = "Unloaded";
        auto data = service.getRenderTextureData(toHandle(screen));
        REQUIRE(data.has_value());
        data->width = 640;
        REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        CHECK(stored.sourceCameraUUID == 4242);
        CHECK(stored.sourceCameraName == "Unloaded");

        // A client that knows only names.
        data->sourceCameraName = "Cam";
        REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        CHECK(stored.sourceCamera == cam);
        CHECK(stored.sourceCameraUUID == s.uuid(cam));

        // It reads the component, changes the name and leaves the handle that came with it.
        data = service.getRenderTextureData(toHandle(screen));
        data->sourceCameraName = "Other";
        REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        CHECK(stored.sourceCamera == other);
        CHECK(stored.sourceCameraUUID == s.uuid(other));

        // The camera was renamed after the client read it.
        data = service.getRenderTextureData(toHandle(screen));
        s.registry.get<components::NameComponent>(other).name = "Renamed";
        REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        CHECK(stored.sourceCamera == other);
        CHECK(stored.sourceCameraName == "Renamed");

        data->sourceCamera = services::EntityHandle::invalid();
        data->sourceCameraName.clear();
        REQUIRE(service.setRenderTextureData(toHandle(screen), *data));
        CHECK((stored.sourceCamera == entt::null));
        CHECK(stored.sourceCameraUUID == 0);
        CHECK(stored.sourceCameraName.empty());
    }
}
