#include <doctest.h>

#include <asset/AssetRef.hpp>
#include <components/Components.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <events/scripting/ScriptingEvents.hpp>
#include <impl/components/CameraComponentService.hpp>
#include <impl/components/UIComponentService.hpp>
#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <impl/render/DayNightSync.hpp>
#include <impl/scene/EntityQueryService.hpp>
#include <impl/scene/EntityStateService.hpp>
#include <impl/scene/HierarchyService.hpp>
#include <resource/AssetLifecycleHelpers.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <scene/EditorSandbox.hpp>
#include <scene/Entity.hpp>
#include <scene/PrimaryCamera.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <selection/SceneSelection.hpp>
#include <serialization/PrefabSerialization.hpp>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include <algorithm>
#include <memory>
#include <vector>

// VK-1967, VK-1968: what takes part in the game. An entity that is switched off, one below such an entity, and a prefab or
// UI layer that is open in an editor window do not.

namespace
{
    entt::entity addUnder(entt::registry& registry, entt::entity parent, bool active = true)
    {
        const entt::entity entity = registry.create();
        registry.emplace<components::NameComponent>(entity).isActive = active;
        if (parent != entt::null)
            registry.emplace<components::ParentComponent>(entity).parent = parent;
        return entity;
    }

    void addCamera(entt::registry& registry, entt::entity entity, bool primary)
    {
        registry.emplace<components::CameraComponent>(entity).isPrimary = primary;
    }

    // A scene in the engine's registry, and the services that open a prefab beside it.
    struct SceneFixture
    {
        entt::registry& registry = scene::EntityRegistry::getRegistry();
        std::shared_ptr<scene::SceneGraphSystem> graph = std::make_shared<scene::SceneGraphSystem>();
        services::EntityStateService state{graph};
        services::EntityQueryService query{graph};
        std::vector<entt::entity> entities;

        ~SceneFixture()
        {
            for (const entt::entity entity : entities)
                if (registry.valid(entity))
                    registry.destroy(entity);
            registry.destroy(graph->GetRoot().getHandle());
        }

        scene::Entity add(const char* name, scene::Entity parent)
        {
            scene::Entity entity(name);
            entities.push_back(entity.getHandle());
            graph->addChild(parent, entity);
            return entity;
        }

        scene::Entity add(const char* name) { return add(name, graph->GetRoot()); }

        bool mark(const scene::Entity& entity, bool tagged)
        {
            return state.markPreviewSandbox(handle(entity), tagged);
        }

        bool isActive(const scene::Entity& entity) const
        {
            return registry.get<components::NameComponent>(entity.getHandle()).isActive;
        }

        bool inTree(const scene::Entity& entity) const
        {
            const auto children = graph->GetRoot().getChildren();
            return std::count(children.begin(), children.end(), entity) == 1;
        }

        static services::EntityHandle handle(const scene::Entity& entity)
        {
            return services::internal::toHandle(entity.getHandle());
        }
    };

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };
}

TEST_SUITE("EditorSandboxPlay")
{
    TEST_CASE("an entity counts in the scene while it and all its parents are active")
    {
        entt::registry registry;
        const entt::entity root = addUnder(registry, entt::null);
        const entt::entity parent = addUnder(registry, root);
        const entt::entity child = addUnder(registry, parent);
        CHECK(scene::isActiveInScene(registry, child));

        auto& parentName = registry.get<components::NameComponent>(parent);
        parentName.isActive = false;
        CHECK_FALSE(scene::isActiveInScene(registry, child));
        CHECK_FALSE(scene::isActiveInScene(registry, parent));
        CHECK(scene::isActiveInScene(registry, root));
        CHECK_FALSE(scene::isActiveInScene(registry, addUnder(registry, child)));

        parentName.isActive = true;
        registry.get<components::NameComponent>(child).isActive = false;
        CHECK_FALSE(scene::isActiveInScene(registry, child));
        CHECK(scene::isActiveInScene(registry, parent));

        const entt::entity nameless = registry.create();
        registry.emplace<components::ParentComponent>(nameless).parent = parent;
        CHECK(scene::isActiveInScene(registry, nameless));

        CHECK_FALSE(scene::isActiveInScene(registry, entt::null));
        registry.destroy(child);
        CHECK_FALSE(scene::isActiveInScene(registry, child));
    }

    TEST_CASE("nothing in an open prefab or UI layer counts, even when its root is active")
    {
        entt::registry registry;
        const entt::entity root = addUnder(registry, entt::null);
        const entt::entity prefab = addUnder(registry, root);
        registry.emplace<components::PreviewSandboxTagComponent>(prefab);
        const entt::entity layer = addUnder(registry, entt::null);
        registry.emplace<components::UIPreviewTagComponent>(layer);

        CHECK_FALSE(scene::isActiveInScene(registry, prefab));
        CHECK_FALSE(scene::isActiveInScene(registry, addUnder(registry, addUnder(registry, prefab))));
        CHECK_FALSE(scene::isActiveInScene(registry, addUnder(registry, layer)));
    }

    TEST_CASE("two entities share a space when both are in the scene or in the same open prefab")
    {
        entt::registry registry;
        const entt::entity root = addUnder(registry, entt::null);
        const entt::entity inScene = addUnder(registry, root);
        const entt::entity prefab = addUnder(registry, root);
        registry.emplace<components::PreviewSandboxTagComponent>(prefab);
        const entt::entity part = addUnder(registry, addUnder(registry, prefab));
        const entt::entity layer = addUnder(registry, entt::null);
        registry.emplace<components::UIPreviewTagComponent>(layer);

        CHECK(scene::editorSandboxRoot(registry, part) == prefab);
        CHECK(scene::editorSandboxRoot(registry, prefab) == prefab);
        CHECK(scene::editorSandboxRoot(registry, inScene) == entt::entity{entt::null});

        CHECK(scene::inSameSpace(registry, inScene, root));
        CHECK(scene::inSameSpace(registry, part, prefab));
        CHECK_FALSE(scene::inSameSpace(registry, part, inScene));
        CHECK_FALSE(scene::inSameSpace(registry, inScene, part));
        CHECK_FALSE(scene::inSameSpace(registry, part, addUnder(registry, layer)));
    }

    TEST_CASE("the game's camera is the active primary one, else the first active one")
    {
        entt::registry registry;
        CHECK(scene::findGameCamera(registry) == entt::entity{entt::null});

        const entt::entity prefab = addUnder(registry, entt::null);
        registry.emplace<components::PreviewSandboxTagComponent>(prefab);
        const entt::entity prefabCamera = addUnder(registry, prefab);
        addCamera(registry, prefabCamera, true);
        const entt::entity hiddenRig = addUnder(registry, entt::null, false);
        const entt::entity hiddenCamera = addUnder(registry, hiddenRig);
        addCamera(registry, hiddenCamera, true);
        CHECK(scene::findGameCamera(registry) == entt::entity{entt::null});

        const entt::entity plain = addUnder(registry, entt::null);
        addCamera(registry, plain, false);
        CHECK(scene::findGameCamera(registry) == plain);

        const entt::entity primary = addUnder(registry, entt::null);
        addCamera(registry, primary, true);
        addCamera(registry, addUnder(registry, entt::null), false);
        CHECK(scene::findGameCamera(registry) == primary);

        registry.get<components::NameComponent>(primary).isActive = false;
        const entt::entity fallback = scene::findGameCamera(registry);
        CHECK(fallback != primary);
        CHECK(fallback != hiddenCamera);
        CHECK(fallback != prefabCamera);
        REQUIRE(registry.valid(fallback));
        CHECK_FALSE(registry.get<components::CameraComponent>(fallback).isPrimary);

        registry.get<components::NameComponent>(hiddenRig).isActive = true;
        CHECK(scene::findGameCamera(registry) == hiddenCamera);
    }

    TEST_CASE("an open prefab survives a cleared scene, and closing it puts it back into the tree")
    {
        SceneFixture f;
        const scene::Entity inScene = f.add("InScene");
        const scene::Entity prefab = f.add("OpenPrefab");
        const scene::Entity part = f.add("Part", prefab);

        REQUIRE(f.mark(prefab, true));
        CHECK_FALSE(f.inTree(prefab));
        CHECK_FALSE(f.isActive(prefab));
        f.graph->clearScene(); // Stop, New Scene, Load Scene
        CHECK_FALSE(f.registry.valid(inScene.getHandle()));
        REQUIRE(f.registry.valid(prefab.getHandle()));
        REQUIRE(f.registry.valid(part.getHandle()));
        CHECK(prefab.getChildren().size() == 1);

        REQUIRE(f.mark(prefab, false));
        CHECK(f.inTree(prefab));
        CHECK(f.isActive(prefab));
        CHECK_FALSE(scene::isInEditorSandbox(f.registry, part.getHandle()));
        f.graph->clearScene();
        CHECK_FALSE(f.registry.valid(prefab.getHandle()));
        CHECK_FALSE(f.mark(prefab, true));
    }

    TEST_CASE("neither the scene's root nor the root of an open prefab or UI layer can be moved")
    {
        SceneFixture f;
        const DispatcherScope scope;
        services::HierarchyService hierarchy{f.graph};
        hierarchy.registerEventHandlers(events::EventDispatcher::instance());
        // Every way to move an entity ends in one of these two commands.
        const auto reparent = [](const scene::Entity& entity, const scene::Entity& parent)
        {
            events::scene::ReparentEntityCommand command;
            command.entity = SceneFixture::handle(entity);
            command.newParent = SceneFixture::handle(parent);
            return events::EventDispatcher::instance().execute(command);
        };
        const auto reorder = [](const scene::Entity& entity, const scene::Entity& parent)
        {
            events::scene::ReorderEntityCommand command;
            command.entity = SceneFixture::handle(entity);
            command.newParent = SceneFixture::handle(parent);
            command.insertIndex = 0;
            return events::EventDispatcher::instance().execute(command);
        };

        const scene::Entity root = f.graph->GetRoot();
        const scene::Entity inScene = f.add("InScene");
        const scene::Entity prefab = f.add("Open");
        const scene::Entity part = f.add("Part", prefab);
        SUBCASE("a prefab") { REQUIRE(f.mark(prefab, true)); }
        SUBCASE("a UI layer")
        {
            services::UIComponentService ui{f.graph};
            REQUIRE(ui.markUIPreviewSandbox(SceneFixture::handle(prefab), true));
        }

        CHECK_FALSE(reparent(root, part));
        CHECK_FALSE(reorder(root, part));
        CHECK_FALSE(reparent(root, prefab));
        CHECK_FALSE(reparent(prefab, root));
        CHECK_FALSE(reorder(prefab, inScene));
        CHECK_FALSE(f.registry.all_of<components::ParentComponent>(root.getHandle()));
        CHECK_FALSE(f.registry.all_of<components::ParentComponent>(prefab.getHandle()));
        CHECK(part.getChildren().empty());
        CHECK(prefab.getChildren().size() == 1);
        CHECK(f.inTree(inScene));
        CHECK(scene::isActiveInScene(f.registry, inScene.getHandle()));

        // What is below them moves in and out as before.
        CHECK(reparent(inScene, part));
        CHECK(scene::isInEditorSandbox(f.registry, inScene.getHandle()));
        CHECK_FALSE(reparent(part, inScene)); // a cycle
        CHECK(reorder(inScene, root));
        CHECK(f.inTree(inScene));
        CHECK(reparent(part, root));
        CHECK(f.inTree(part));
    }

    TEST_CASE("the scene's root cannot be deleted, and nothing in the scene is touched by the attempt")
    {
        int detached = 0;
        int deleted = 0;
        SceneFixture f;
        const DispatcherScope scope;
        auto& dispatcher = events::EventDispatcher::instance();
        services::HierarchyService hierarchy{f.graph};
        hierarchy.registerEventHandlers(dispatcher);
        f.state.registerEventHandlers(dispatcher);
        dispatcher.registerCommandHandler<events::scripting::DetachScriptCommand>(
            [&detached, &f](const events::scripting::DetachScriptCommand& command)
            {
                ++detached;
                // As the script service does: the entry goes, and a delete asks again until no script is left.
                auto& scripts = f.registry.get<components::ScriptComponent>(
                    services::internal::fromHandle(command.entity)).scripts;
                std::erase_if(scripts, [&command](const auto& entry) { return entry.scriptPath == command.scriptPath; });
                return true;
            });
        dispatcher.subscribe<events::scene::EntityDeletedNotification>(
            [&deleted](const events::scene::EntityDeletedNotification&) { ++deleted; });
        // What a script's Entity.destroy(), the editor and the MCP tools send.
        const auto remove = [&dispatcher](const scene::Entity& entity)
        {
            events::scene::DeleteEntityCommand command;
            command.entity = SceneFixture::handle(entity);
            return dispatcher.execute(command);
        };

        const scene::Entity root = f.graph->GetRoot();
        const scene::Entity unit = f.add("Unit");
        const scene::Entity weapon = f.add("Weapon", unit);
        const scene::Entity prefab = f.add("Open");
        REQUIRE(f.mark(prefab, true));
        f.registry.emplace<components::ScriptComponent>(weapon.getHandle()).scripts.emplace_back().instanceId = 1;
        f.state.setSelectedEntities({SceneFixture::handle(unit)});

        CHECK_FALSE(remove(root));
        CHECK(detached == 0);
        CHECK(deleted == 0);
        CHECK(f.inTree(unit));
        CHECK(f.registry.valid(weapon.getHandle()));
        CHECK(f.state.getSelectedEntities().size() == 1);

        // Everything else can be deleted, the root of an open prefab too: that is how its window closes it.
        CHECK(remove(unit));
        CHECK(detached == 1);
        CHECK(deleted == 2);
        CHECK_FALSE(f.registry.valid(unit.getHandle()));
        CHECK_FALSE(f.registry.valid(weapon.getHandle()));
        CHECK(f.state.getSelectedEntities().empty());
        CHECK(remove(prefab));
        CHECK_FALSE(f.registry.valid(prefab.getHandle()));
        CHECK(f.registry.valid(root.getHandle()));
    }

    TEST_CASE("the Scene Graph panel and the viewport get only the scene's part of the selection")
    {
        SceneFixture f;
        const DispatcherScope scope;
        f.state.registerEventHandlers(events::EventDispatcher::instance());
        services::UIComponentService ui{f.graph};
        const scene::Entity first = f.add("First");
        const scene::Entity second = f.add("Second", first);
        const scene::Entity layer = f.add("Layer");
        const scene::Entity widget = f.add("Widget", layer);
        const scene::Entity prefab = f.add("Prefab");
        const scene::Entity part = f.add("Part", prefab);
        REQUIRE(ui.markUIPreviewSandbox(SceneFixture::handle(layer), true));
        REQUIRE(f.mark(prefab, true));
        const auto select = [&f](std::initializer_list<scene::Entity> entities)
        {
            std::vector<services::EntityHandle> handles;
            for (const scene::Entity& entity : entities)
                handles.push_back(SceneFixture::handle(entity));
            f.state.setSelectedEntities(handles);
        };

        select({widget, second, part, first, layer, prefab});
        const std::vector<services::EntityHandle> expected{SceneFixture::handle(second), SceneFixture::handle(first)};
        CHECK((selection::selectedInScene() == expected)); // in order: the first one is the active one

        select({widget});
        CHECK(selection::selectedInScene().empty());
        CHECK(f.state.getSelectedEntity() == SceneFixture::handle(widget)); // still selected for its own window
    }

    TEST_CASE("an open prefab keeps world transforms, relative to its own root")
    {
        SceneFixture f;
        scene::Entity prefab = f.add("OpenPrefab");
        scene::Entity part = f.add("Part", prefab);
        prefab.getComponent<components::TransformComponent>().position = glm::vec3(10.0f, 0.0f, 0.0f);
        part.getComponent<components::TransformComponent>().position = glm::vec3(0.0f, 2.0f, 0.0f);
        REQUIRE(f.mark(prefab, true));
        const auto worldPosition = [&part]
        {
            return glm::vec3(part.getComponent<components::WorldTransformComponent>().worldMatrix[3]);
        };

        f.graph->updateWorldTransforms();
        CHECK(worldPosition() == glm::vec3(10.0f, 2.0f, 0.0f));

        auto& transform = part.getComponent<components::TransformComponent>();
        transform.position.y = 5.0f; // the inspector or the gizmo
        transform.isDirty = true;
        f.graph->updateWorldTransforms();
        CHECK(worldPosition() == glm::vec3(10.0f, 5.0f, 0.0f));
    }

    TEST_CASE("the prefab's own active flag is what the inspector shows and what is saved")
    {
        SceneFixture f;
        const scene::Entity prefab = f.add("OpenPrefab");
        const scene::Entity part = f.add("Part", prefab);
        const auto savedActive = [&prefab]
        {
            return serialization::PrefabSerialization::serializeEntityTree(prefab).at("isActive").get<bool>();
        };
        const auto checkShown = [&](bool active)
        {
            const auto root = f.query.getEntity(SceneFixture::handle(prefab));
            const auto child = f.query.getEntity(SceneFixture::handle(part));
            REQUIRE(root.has_value());
            REQUIRE(child.has_value());
            CHECK(root->isActive == active);
            CHECK(root->isEffectivelyActive == active);
            CHECK(child->isActive);
            CHECK(child->isEffectivelyActive == active); // false shows "a parent entity is inactive"
        };

        bool authored = true;
        SUBCASE("an active prefab") {}
        SUBCASE("an inactive prefab") { authored = false; }
        f.state.setEntityActive(SceneFixture::handle(prefab), authored);
        REQUIRE(f.mark(prefab, true));
        CHECK(savedActive() == authored);
        REQUIRE(f.mark(prefab, true)); // twice: the held flag is not taken for the authored one
        checkShown(authored);
        CHECK(savedActive() == authored);

        f.state.setEntityActive(SceneFixture::handle(prefab), !authored);
        CHECK_FALSE(f.isActive(prefab));
        checkShown(!authored);
        CHECK(savedActive() == !authored);

        REQUIRE(f.mark(prefab, false));
        CHECK(f.isActive(prefab) == !authored);
        CHECK(savedActive() == !authored);
    }

    TEST_CASE("a UI layer is opened and closed the same way, also without a scene graph")
    {
        SceneFixture f;
        const scene::Entity layer = f.add("Layer");
        const services::EntityHandle handle = SceneFixture::handle(layer);
        services::UIComponentService ui{f.graph};
        REQUIRE(ui.markUIPreviewSandbox(handle, true));
        CHECK_FALSE(f.inTree(layer));
        CHECK_FALSE(f.isActive(layer));
        REQUIRE(ui.markUIPreviewSandbox(handle, false));
        CHECK(f.inTree(layer));
        CHECK(f.isActive(layer));

        services::UIComponentService alone{nullptr};
        REQUIRE(alone.markUIPreviewSandbox(handle, true));
        REQUIRE(alone.markUIPreviewSandbox(handle, false));
        CHECK(f.isActive(layer));
        CHECK_FALSE(f.inTree(layer));
    }

    TEST_CASE("a primary camera in an open prefab leaves the scene's camera alone")
    {
        SceneFixture f;
        services::CameraComponentService cameras{f.graph};
        const scene::Entity inScene = f.add("SceneCamera");
        const scene::Entity other = f.add("OtherCamera");
        const scene::Entity prefab = f.add("OpenPrefab");
        const scene::Entity inPrefab = f.add("PrefabCamera", prefab);
        addCamera(f.registry, inScene.getHandle(), true);
        addCamera(f.registry, other.getHandle(), false);
        addCamera(f.registry, inPrefab.getHandle(), false);
        REQUIRE(f.mark(prefab, true));
        const auto isPrimary = [&f](const scene::Entity& entity)
        {
            return f.registry.get<components::CameraComponent>(entity.getHandle()).isPrimary;
        };
        const auto makePrimary = [&](const scene::Entity& entity)
        {
            auto data = cameras.getCameraData(SceneFixture::handle(entity));
            REQUIRE(data.has_value());
            data->isPrimary = true;
            REQUIRE(cameras.setCameraData(SceneFixture::handle(entity), *data));
        };

        makePrimary(inPrefab);
        CHECK(isPrimary(inPrefab));
        CHECK(isPrimary(inScene));

        makePrimary(other);
        CHECK(isPrimary(other));
        CHECK_FALSE(isPrimary(inScene));
        CHECK(isPrimary(inPrefab));
    }

    TEST_CASE("a camera that becomes primary takes the flag from a camera that is switched off as well")
    {
        SceneFixture f;
        services::CameraComponentService cameras{f.graph};
        const scene::Entity rig = f.add("Rig");
        const scene::Entity before = f.add("Before", rig);
        const scene::Entity after = f.add("After");
        addCamera(f.registry, before.getHandle(), true);
        addCamera(f.registry, after.getHandle(), false);
        SUBCASE("through its parent") { f.state.setEntityActive(SceneFixture::handle(rig), false); }
        SUBCASE("by itself") { f.state.setEntityActive(SceneFixture::handle(before), false); }

        auto data = cameras.getCameraData(SceneFixture::handle(after));
        REQUIRE(data.has_value());
        data->isPrimary = true;
        REQUIRE(cameras.setCameraData(SceneFixture::handle(after), *data));
        f.state.setEntityActive(SceneFixture::handle(rig), true);
        f.state.setEntityActive(SceneFixture::handle(before), true);

        CHECK(f.registry.get<components::CameraComponent>(after.getHandle()).isPrimary);
        CHECK_FALSE(f.registry.get<components::CameraComponent>(before.getHandle()).isPrimary);
        CHECK(scene::findGameCamera(f.registry) == after.getHandle());
    }

    TEST_CASE("the assets of an open prefab stay counted when the scene is cleared")
    {
        SceneFixture f;
        const DispatcherScope scope;
        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        const asset::AssetRef mesh = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const auto addMesh = [&](const scene::Entity& entity)
        {
            f.registry.emplace<components::MeshComponent>(entity.getHandle()).meshRef = mesh;
            resource::acquireEntityAssets(entity, lifecycle); // as whoever creates it does
        };
        const auto count = [&] { return lifecycle.getAssetEntry(mesh.getGUID()).refCount; };

        const scene::Entity prefab = f.add("OpenPrefab");
        const scene::Entity part = f.add("Part", prefab);
        addMesh(part);
        REQUIRE(f.mark(prefab, true));
        addMesh(f.add("InScene"));
        REQUIRE(count() == 2);

        f.graph->clearScene();
        events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});
        CHECK(count() == 1);

        SUBCASE("New Scene: the scene that uses the mesh again keeps it when the window closes")
        {
            addMesh(f.add("InNewScene"));
            CHECK(count() == 2);
            events::scene::EntityDeletedNotification deleted;
            deleted.entity = SceneFixture::handle(part);
            events::EventDispatcher::instance().publish(deleted);
            CHECK(count() == 1);
        }
        SUBCASE("Load and Stop: the prefab is not counted a second time")
        {
            f.registry.emplace<components::MeshComponent>(f.add("Loaded").getHandle()).meshRef = mesh;
            events::EventDispatcher::instance().publish(events::scene::SceneLoadedNotification{});
            CHECK(count() == 2);
        }
    }

    TEST_CASE("the light of an open prefab is not the scene's sun")
    {
        entt::registry registry;
        const entt::entity prefab = addUnder(registry, entt::null);
        registry.emplace<components::PreviewSandboxTagComponent>(prefab);
        registry.emplace<components::DirectionalLightComponent>(addUnder(registry, prefab));
        CHECK_FALSE(services::findSunEntity(registry, false).has_value());

        const entt::entity sun = addUnder(registry, entt::null, false);
        registry.emplace<components::DirectionalLightComponent>(sun);
        CHECK(services::findSunEntity(registry, false) == sun); // in any state
    }

    TEST_CASE("a lookup finds the scene's entities, or those of the prefab it is asked for")
    {
        SceneFixture f;
        const scene::Entity prefab = f.add("SandboxLookup");
        const scene::Entity part = f.add("SandboxLookup", prefab);
        f.registry.emplace<components::RenderTextureComponent>(part.getHandle());
        REQUIRE(f.mark(prefab, true));
        CHECK_FALSE(f.query.findEntityByName("SandboxLookup").has_value());
        CHECK(f.query.findEntitiesByName("SandboxLookup").empty());

        const scene::Entity inScene = f.add("SandboxLookup");
        f.registry.emplace<components::RenderTextureComponent>(inScene.getHandle());
        const services::EntityHandle sceneHandle = SceneFixture::handle(inScene);
        const services::EntityHandle partHandle = SceneFixture::handle(part);
        CHECK(f.query.findEntityByName("SandboxLookup") == sceneHandle);
        CHECK(f.query.findEntitiesByName("SandboxLookup") == std::vector{sceneHandle});

        const auto finds = [&f](services::EntityHandle sameSpaceAs, services::EntityHandle wanted)
        {
            const auto found = f.query.getEntitiesWithComponent(services::ComponentTypeId::RenderTexture, sameSpaceAs);
            return std::find(found.begin(), found.end(), wanted) != found.end();
        };
        CHECK(finds(services::EntityHandle::invalid(), sceneHandle));
        CHECK_FALSE(finds(services::EntityHandle::invalid(), partHandle));
        CHECK(finds(sceneHandle, sceneHandle));
        CHECK_FALSE(finds(sceneHandle, partHandle));
        CHECK(finds(SceneFixture::handle(prefab), partHandle));
        CHECK_FALSE(finds(partHandle, sceneHandle));
    }
}
