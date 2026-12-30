#include <doctest.h>

#include "test_scene_stubs.hpp"

#include <components/ComponentClone.hpp>
#include <components/Components.hpp>
#include <events/EventDispatcher.hpp>
#include <events/project/SceneEvents.hpp>
#include <events/scene/SceneManagementEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <impl/editor/EditorModeServiceImpl.hpp>
#include <impl/scene/ScenePersistenceService.hpp>
#include <render/FlipbookMath.hpp>
#include <scene/BillboardAnimation.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>

#include <filesystem>
#include <memory>
#include <optional>

// VK-1932: a play-once billboard starts when it is first drawn. The start is a point on Timer::getShaderTime(), a clock
// that begins at 0 in every process, so it is runtime state: nothing saves it and every way to create a billboard
// leaves it empty.

namespace
{
    namespace fs = std::filesystem;
    using components::BillboardComponent;

    BillboardComponent playOnce()
    {
        BillboardComponent billboard;
        billboard.editorOnly = false;
        billboard.loopAnimation = false;
        billboard.flipbookColumns = 4;
        billboard.flipbookRows = 2;
        billboard.flipbookFrameRate = 8.0f; // one cycle takes a second
        return billboard;
    }

    struct LocalScene
    {
        entt::registry registry;

        entt::entity make(const BillboardComponent& billboard, entt::entity parent = entt::null, bool active = true)
        {
            const entt::entity entity = registry.create();
            registry.emplace<components::NameComponent>(entity).isActive = active;
            if (parent != entt::null)
                registry.emplace<components::ParentComponent>(entity).parent = parent;
            registry.emplace<BillboardComponent>(entity, billboard);
            return entity;
        }

        std::optional<float> startOf(entt::entity entity) const
        {
            return registry.get<BillboardComponent>(entity).animStartTime;
        }
    };

    // The dispatcher is process-wide, so both ends of a test clear it.
    struct DispatcherReset
    {
        DispatcherReset() { events::EventDispatcher::instance().clear(); }
        ~DispatcherReset() { events::EventDispatcher::instance().clear(); }
    };

    int startedBillboards()
    {
        int count = 0;
        for (auto [entity, billboard] : scene::EntityRegistry::getRegistry().view<BillboardComponent>().each())
            count += billboard.animStartTime.has_value() ? 1 : 0;
        return count;
    }
}

TEST_SUITE("BillboardAnimation")
{
    TEST_CASE("a visible play-once billboard starts at the first frame that draws it, and only then")
    {
        LocalScene scene;
        const entt::entity marker = scene.make(playOnce());

        scene::startBillboardAnimations(scene.registry, 300.0f);
        REQUIRE(scene.startOf(marker) == 300.0f);
        scene::startBillboardAnimations(scene.registry, 300.5f);
        CHECK(scene.startOf(marker) == 300.0f);

        // Eight frames at 8 fps from the start: unfinished half way, finished after a second.
        CHECK_FALSE(render::flipbookFinished(300.5f - *scene.startOf(marker), 8.0f, 4, 2, false));
        CHECK(render::flipbookFinished(301.0f - *scene.startOf(marker), 8.0f, 4, 2, false));
    }

    TEST_CASE("what is not drawn does not start; a looping billboard needs no start")
    {
        LocalScene scene;
        BillboardComponent looping = playOnce();
        looping.loopAnimation = true;
        BillboardComponent hidden = playOnce();
        hidden.editorOnly = true;

        const entt::entity loop = scene.make(looping);
        const entt::entity hiddenMarker = scene.make(hidden);
        const entt::entity inactive = scene.make(playOnce(), entt::null, false);
        const entt::entity underInactive = scene.make(playOnce(), inactive);

        scene::startBillboardAnimations(scene.registry, 10.0f);
        CHECK_FALSE(scene.startOf(loop).has_value());
        CHECK_FALSE(scene.startOf(hiddenMarker).has_value());
        CHECK_FALSE(scene.startOf(inactive).has_value());
        CHECK_FALSE(scene.startOf(underInactive).has_value());

        // Shown and activated later: they start then.
        scene.registry.get<BillboardComponent>(hiddenMarker).editorOnly = false;
        scene.registry.get<components::NameComponent>(inactive).isActive = true;
        scene::startBillboardAnimations(scene.registry, 20.0f);
        CHECK(scene.startOf(hiddenMarker) == 20.0f);
        CHECK(scene.startOf(inactive) == 20.0f);
        CHECK(scene.startOf(underInactive) == 20.0f);
    }

    TEST_CASE("after a reset the animation plays again")
    {
        LocalScene scene;
        const entt::entity marker = scene.make(playOnce());
        scene::startBillboardAnimations(scene.registry, 1.0f);
        scene::resetBillboardAnimations(scene.registry);
        CHECK_FALSE(scene.startOf(marker).has_value());
        scene::startBillboardAnimations(scene.registry, 9.0f);
        CHECK(scene.startOf(marker) == 9.0f);
    }

    TEST_CASE("a duplicated billboard starts its own animation")
    {
        scene::Entity source("VK1932_Source");
        scene::Entity copy("VK1932_Copy");
        source.addOrReplaceComponent<BillboardComponent>(playOnce()).animStartTime = 4.0f;

        components::cloneOptionalComponents(source, copy);
        REQUIRE(copy.hasComponent<BillboardComponent>());
        CHECK(copy.getComponent<BillboardComponent>().flipbookColumns == 4u);
        CHECK_FALSE(copy.getComponent<BillboardComponent>().animStartTime.has_value());

        auto& registry = scene::EntityRegistry::getRegistry();
        registry.destroy(source.getHandle());
        registry.destroy(copy.getHandle());
    }

    TEST_CASE("a scene load ends with no started billboard, before anyone hears that it completed")
    {
        const DispatcherReset dispatcherReset;
        test_scene_stubs::stubSceneLoadCommands();
        auto& dispatcher = events::EventDispatcher::instance();
        auto graph = std::make_shared<scene::SceneGraphSystem>();
        services::ScenePersistenceService persistence(graph, nullptr);

        const fs::path directory = fs::temp_directory_path() / "vf_billboard_animation_tests";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        fs::create_directories(directory);
        const std::string scenePath = (directory / "Explosion.vfScene").string();

        // An entity's progress event comes before its own components are read, so the child's event is the one that
        // finds the root's billboard.
        graph->GetRoot().addOrReplaceComponent<BillboardComponent>(playOnce());
        scene::Entity smoke("Smoke");
        smoke.addOrReplaceComponent<BillboardComponent>(playOnce());
        graph->addChild(graph->GetRoot(), smoke);
        REQUIRE(persistence.saveScene(scenePath));

        SUBCASE("loaded in one frame") {}
        SUBCASE("loaded over several frames, as in the Runtime") { persistence.setIncrementalLoadBudget(1); }

        // The Runtime draws while a scene loads, so billboards start before the load ends.
        int startedDuringLoad = 0;
        const events::ScopedSubscription progress(
            dispatcher.subscribe<events::scene::SceneLoadingProgressUpdatedNotification>(
                [&](const events::scene::SceneLoadingProgressUpdatedNotification&)
                {
                    scene::startBillboardAnimations(scene::EntityRegistry::getRegistry(), 7.0f);
                    startedDuringLoad = startedBillboards();
                }));
        // SaveService puts a slot's starts back here, so the reset must not come after it.
        int startedAtCompletion = -1;
        const events::ScopedSubscription completed(
            dispatcher.subscribe<events::scene::SceneLoadingCompletedNotification>(
                [&](const events::scene::SceneLoadingCompletedNotification& n)
                {
                    REQUIRE(n.success);
                    startedAtCompletion = startedBillboards();
                    graph->GetRoot().getComponent<BillboardComponent>().animStartTime = 3.0f;
                }));

        REQUIRE(persistence.loadScene(scenePath));
        for (int frame = 0; frame < 4 && startedAtCompletion < 0; ++frame)
            persistence.update();
        CHECK(startedDuringLoad > 0);
        CHECK(startedAtCompletion == 0);
        CHECK(graph->GetRoot().getComponent<BillboardComponent>().animStartTime == 3.0f);

        graph->clearScene();
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity root = graph->GetRoot().getHandle();
        if (registry.valid(root))
            registry.destroy(root);
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("Play starts with no started billboard")
    {
        const DispatcherReset dispatcherReset;
        events::EventDispatcher::instance().registerCommandHandler<events::scene::CaptureSceneSnapshotCommand>(
            [](const events::scene::CaptureSceneSnapshotCommand&) { return true; });

        scene::Entity marker("VK1932_Marker");
        marker.addOrReplaceComponent<BillboardComponent>(playOnce()).animStartTime = 2.0f; // it ran in Edit mode

        services::EditorModeServiceImpl mode(std::make_shared<scene::SceneGraphSystem>());
        mode.setMode(services::EditorMode::Play);
        CHECK_FALSE(marker.getComponent<BillboardComponent>().animStartTime.has_value());

        scene::EntityRegistry::getRegistry().destroy(marker.getHandle());
    }
}
