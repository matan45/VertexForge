#include <doctest.h>

// VK-1448: formalize the OPTIONAL onLateUpdate script lifecycle hook. The runtime plumbing
// already exists (ScriptingServiceImpl::lateUpdateScripts -> IScriptingProvider::callOnLateUpdate,
// scheduled after the Navmesh task in Runtime + Editor Play). These CPU-only tests lock the
// service-level FIRING CONTRACT of onLateUpdate against regression, with a mock provider in place
// of the real mType interpreter. True frame-graph ordering (onUpdate -> Navmesh -> onLateUpdate)
// is enforced by the task graph and asserted by code review, not here.

#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <components/Components.hpp>

#include <events/EventDispatcher.hpp>
#include <events/destruction/DestructionEvents.hpp>
#include <events/physics/PhysicsEvents.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <events/scene/SceneSettingsEvents.hpp>
#include <impl/destruction/DamagePropagationManager.hpp>
#include <impl/destruction/DebrisManager.hpp>
#include <impl/destruction/DestructionServiceImpl.hpp>
#include <impl/scene/EntityStateService.hpp>
#include <impl/scene/HierarchyService.hpp>
#include <impl/scripting/ScriptingServiceImpl.hpp>
#include <providers/scripting/IScriptingProvider.hpp>   // also pulls data/ScriptTypes + EntityHandle
#include <data/EntityConversion.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>
#include <string>
#include <optional>
#include <any>
#include <cstdint>
#include <utility>

namespace
{
    struct Recorded
    {
        std::string method;
        uint64_t instanceId;
        float dt;
    };

    // Records callOnUpdate / callOnLateUpdate; every other IScriptingProvider method is a trivial
    // stub returning a default so the mock is concrete. Keyed assertions use unique instanceIds
    // because the global EntityRegistry (and therefore lateUpdateScripts' iteration) is shared
    // across the whole Tests process.
    class MockScriptingProvider : public services::IScriptingProvider
    {
    public:
        std::vector<Recorded> calls;
        std::vector<services::EntityHandle> loadedFor;
        uint64_t loadAs = 0; // the instance id of the next loaded script; 0: it does not load
        // What the scripts do, run inside each recorded hook.
        std::function<void(const std::string& method, uint64_t id)> script;

        void record(const std::string& method, uint64_t id, float dt = 0.0f)
        {
            calls.push_back({method, id, dt});
            if (script) script(method, id);
        }
        int count(const std::string& method, uint64_t id) const
        {
            return static_cast<int>(std::count_if(calls.begin(), calls.end(), [&](const Recorded& c)
                                                  { return c.method == method && c.instanceId == id; }));
        }

        int countLate(uint64_t id) const
        {
            int n = 0;
            for (const auto& c : calls)
                if (c.method == "onLateUpdate" && c.instanceId == id) ++n;
            return n;
        }
        const Recorded* firstLate(uint64_t id) const
        {
            for (const auto& c : calls)
                if (c.method == "onLateUpdate" && c.instanceId == id) return &c;
            return nullptr;
        }
        int indexOf(const std::string& method, uint64_t id) const
        {
            for (int i = 0; i < static_cast<int>(calls.size()); ++i)
                if (calls[i].method == method && calls[i].instanceId == id) return i;
            return -1;
        }

        // --- recorded ---
        void callOnLateUpdate(uint64_t id, float dt) override { record("onLateUpdate", id, dt); }
        void callOnUpdate(uint64_t id, float dt) override { record("onUpdate", id, dt); }

        // --- VM lifecycle ---
        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }

        // --- build ---
        services::ScriptBuildResult buildScripts(const std::string&) override { return {}; }
        void cleanScripts(const std::string&) override {}
        bool isCompiled() const override { return true; }
        bool loadCompiledScripts(const std::string&) override { return true; }

        // --- loading ---
        std::optional<services::ScriptInstanceInfo> loadScript(const std::string&, services::EntityHandle entity) override
        {
            loadedFor.push_back(entity);
            if (loadAs == 0) return std::nullopt;
            services::ScriptInstanceInfo info;
            info.instanceId = std::exchange(loadAs, 0);
            return info;
        }
        void unloadScript(uint64_t id) override { calls.push_back({"unload", id, 0.0f}); }
        void unloadAllScripts() override {}
        bool isScriptLoaded(uint64_t) const override { return true; }

        // --- other lifecycle ---
        void callOnStart(uint64_t) override {}
        void callOnFixedUpdate(uint64_t id, float dt) override { record("onFixedUpdate", id, dt); }
        void callOnEnable(uint64_t id) override { record("onEnable", id); }
        void callOnDisable(uint64_t id) override { record("onDisable", id); }
        void callOnDestroy(uint64_t id) override { record("onDestroy", id); }

        // --- coroutines ---
        void tickCoroutines(float) override {}
        void tickFixedUpdateCoroutines() override {}

        // --- misc ---
        std::string callMethodWithReturn(uint64_t, const std::string&, const std::vector<std::any>&) override { return {}; }
        bool hasMethod(uint64_t, const std::string&, size_t) const override { return false; }
        void playVFX(uint64_t id) override { record("onStart", id); }
        void setInstancePriority(uint64_t, int) override {}

        // --- error handling ---
        std::optional<services::ScriptError> getLastError() const override { return std::nullopt; }
        void clearError() override {}

        // --- library / debugger ---
        void setScriptLibraryPath(const std::string&) override {}
        void startDebugServer(int) override {}
        void stopDebugServer() override {}
        bool isDebuggerActive() const override { return false; }

        // --- plugin natives ---
        void registerPluginNativeFunction(const std::string&, std::any) override {}
        void unregisterPluginNativeFunction(const std::string&) override {}

        // --- save / load ---
        std::string getInstanceState(uint64_t) override { return {}; }
        bool setInstanceState(uint64_t, const std::string&) override { return true; }
        bool isSaveableInstance(uint64_t) const override { return false; }
        std::vector<uint64_t> getAllInstanceIds() const override { return {}; }
        services::EntityHandle getInstanceEntity(uint64_t) const override { return services::EntityHandle::invalid(); }
        std::string getInstanceClassName(uint64_t) const override { return {}; }
        std::string getInstanceScriptPath(uint64_t) const override { return {}; }
    };

    // Builds an entity owning one ScriptComponent with a single ScriptEntry. instanceId != 0 marks
    // the script "loaded"; started/enabled drive the lateUpdateScripts gate.
    scene::Entity makeScriptedEntity(const std::string& name, uint64_t instanceId, bool enabled, bool started)
    {
        scene::Entity e(name);  // adds NameComponent(isActive=true) + UUID + Transform
        auto& sc = e.addComponent<components::ScriptComponent>();
        components::ScriptEntry entry;
        entry.scriptPath = "test://" + name;
        entry.enabled = enabled;
        entry.started = started;
        entry.instanceId = instanceId;
        sc.scripts.push_back(entry);
        return e;
    }

    void destroyEntity(scene::Entity& e)
    {
        scene::EntityRegistry::getRegistry().destroy(e.getHandle());
    }
}

TEST_SUITE("ScriptingLifecycle")
{
    TEST_CASE("onLateUpdate fires once with the forwarded deltaTime for an enabled+started script")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1448001;
        auto e = makeScriptedEntity("LateUpdateActive", ID, /*enabled*/ true, /*started*/ true);

        service.lateUpdateScripts(0.016f);

        CHECK(provider.countLate(ID) == 1);
        REQUIRE(provider.firstLate(ID) != nullptr);
        CHECK(provider.firstLate(ID)->dt == doctest::Approx(0.016f));

        destroyEntity(e);
    }

    TEST_CASE("onLateUpdate does not fire when the script entry is disabled")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1448002;
        auto e = makeScriptedEntity("LateUpdateDisabled", ID, /*enabled*/ false, /*started*/ true);

        service.lateUpdateScripts(0.016f);

        CHECK(provider.countLate(ID) == 0);
        destroyEntity(e);
    }

    TEST_CASE("onLateUpdate does not fire before the script has started")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1448003;
        auto e = makeScriptedEntity("LateUpdateNotStarted", ID, /*enabled*/ true, /*started*/ false);

        service.lateUpdateScripts(0.016f);

        CHECK(provider.countLate(ID) == 0);
        destroyEntity(e);
    }

    TEST_CASE("onLateUpdate does not fire when the script has no loaded instance (instanceId == 0)")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        auto e = makeScriptedEntity("LateUpdateUnloaded", /*instanceId*/ 0, /*enabled*/ true, /*started*/ true);

        service.lateUpdateScripts(0.016f);

        // No onLateUpdate may be recorded for the unloaded (instanceId 0) entry.
        CHECK(provider.indexOf("onLateUpdate", 0) == -1);
        destroyEntity(e);
    }

    TEST_CASE("onLateUpdate does not fire for an inactive entity")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1448004;
        auto e = makeScriptedEntity("LateUpdateInactive", ID, /*enabled*/ true, /*started*/ true);
        e.getComponent<components::NameComponent>().isActive = false;

        service.lateUpdateScripts(0.016f);

        CHECK(provider.countLate(ID) == 0);
        destroyEntity(e);
    }

    TEST_CASE("VK-1967: a script pauses while a parent is switched off and goes on afterwards")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1967001;
        scene::Entity parent("SwitchedParent");
        auto e = makeScriptedEntity("ScriptBelow", ID, /*enabled*/ true, /*started*/ true);
        parent.addChildren(e);

        parent.getComponent<components::NameComponent>().isActive = false;
        service.updateScripts(0.016f);
        service.lateUpdateScripts(0.016f);
        CHECK(provider.indexOf("onUpdate", ID) == -1);
        CHECK(provider.countLate(ID) == 0);

        parent.getComponent<components::NameComponent>().isActive = true;
        service.updateScripts(0.016f);
        service.lateUpdateScripts(0.016f);
        CHECK(provider.indexOf("onUpdate", ID) >= 0);
        CHECK(provider.countLate(ID) == 1);

        destroyEntity(e);
        destroyEntity(parent);
    }

    TEST_CASE("VK-1967: the scripts of an open prefab get no instance in Play")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        scene::Entity prefab("OpenPrefab");
        prefab.addComponent<components::PreviewSandboxTagComponent>();
        auto inPrefab = makeScriptedEntity("ScriptInPrefab", /*instanceId*/ 0, /*enabled*/ true, /*started*/ false);
        prefab.addChildren(inPrefab);
        auto inScene = makeScriptedEntity("ScriptInScene", /*instanceId*/ 0, /*enabled*/ true, /*started*/ false);
        for (auto* entity : {&inPrefab, &inScene}) // a relative path would ask for the project
            entity->getComponent<components::ScriptComponent>().scripts[0].scriptPath = "C:/VertexForgeTest/Script.mt";

        service.updateScripts(0.016f);
        const auto loaded = [&provider](const scene::Entity& entity)
        {
            return std::count(provider.loadedFor.begin(), provider.loadedFor.end(),
                              services::internal::toHandle(entity.getHandle()));
        };
        CHECK(loaded(inPrefab) == 0);
        CHECK(loaded(inScene) == 1);

        destroyEntity(inPrefab);
        destroyEntity(prefab);
        destroyEntity(inScene);
    }

    TEST_CASE("onLateUpdate fires once per started entry on the same entity")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID_A = 1448005;
        const uint64_t ID_B = 1448006;

        scene::Entity e("LateUpdateTwoScripts");
        auto& sc = e.addComponent<components::ScriptComponent>();
        components::ScriptEntry a;
        a.scriptPath = "test://A"; a.enabled = true; a.started = true; a.instanceId = ID_A; a.inputPriority = 10;
        components::ScriptEntry b;
        b.scriptPath = "test://B"; b.enabled = true; b.started = true; b.instanceId = ID_B; b.inputPriority = 0;
        sc.scripts.push_back(a);
        sc.scripts.push_back(b);

        service.lateUpdateScripts(0.033f);

        CHECK(provider.countLate(ID_A) == 1);
        CHECK(provider.countLate(ID_B) == 1);

        destroyEntity(e);
    }

    TEST_CASE("deleting an entity ends each of its scripts")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        service.registerEventHandlers();
        services::HierarchyService hierarchy(sceneGraph);
        hierarchy.registerEventHandlers(dispatcher);
        services::EntityStateService state(sceneGraph); // answers what is selected
        state.registerEventHandlers(dispatcher);

        const uint64_t ids[] = {1448020, 1448021, 1448022};
        auto entity = makeScriptedEntity("DeletedWithThreeScripts", ids[0], /*enabled*/ true, /*started*/ true);
        auto& scripts = entity.getComponent<components::ScriptComponent>().scripts;
        for (const uint64_t id : {ids[1], ids[2]})
        {
            components::ScriptEntry entry;
            entry.scriptPath = "test://script" + std::to_string(id);
            entry.started = true;
            entry.instanceId = id;
            scripts.push_back(entry);
        }
        sceneGraph->addChild(sceneGraph->GetRoot(), entity);

        events::scene::DeleteEntityCommand command;
        command.entity = services::internal::toHandle(entity.getHandle());
        CHECK(dispatcher.execute(command));
        for (const uint64_t id : ids)
        {
            CAPTURE(id);
            const int destroyed = provider.indexOf("onDestroy", id);
            CHECK(destroyed >= 0);
            CHECK(provider.indexOf("unload", id) > destroyed);
        }
        CHECK_FALSE(entity.isAlive());
        dispatcher.clear();
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("an onDestroy that changes the deleted entity decides what goes with it")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        service.registerEventHandlers();
        services::HierarchyService hierarchy(sceneGraph);
        hierarchy.registerEventHandlers(dispatcher);
        services::EntityStateService state(sceneGraph);
        state.registerEventHandlers(dispatcher);

        constexpr uint64_t ID = 1448030;
        auto parent = makeScriptedEntity("DeletedParent", ID, /*enabled*/ true, /*started*/ true);
        scene::Entity rescued("Rescued");
        scene::Entity doomed("Doomed");
        sceneGraph->addChild(sceneGraph->GetRoot(), parent);
        sceneGraph->addChild(parent, rescued);
        sceneGraph->addChild(parent, doomed);
        const services::EntityHandle parentHandle = services::internal::toHandle(parent.getHandle());

        std::vector<services::EntityHandle> deleted;
        const events::ScopedSubscription listener(dispatcher.subscribe<events::scene::EntityDeletedNotification>(
            [&deleted](const events::scene::EntityDeletedNotification& n) { deleted.push_back(n.entity); }));
        const auto deleteParent = [&]
        {
            events::scene::DeleteEntityCommand command;
            command.entity = parentHandle;
            return dispatcher.execute(command);
        };

        std::vector<services::EntityHandle> expected{parentHandle, services::internal::toHandle(doomed.getHandle())};
        bool rescues = false;
        SUBCASE("moves a child out and makes another")
        {
            rescues = true;
            provider.script = [&](const std::string& method, uint64_t)
            {
                if (method != "onDestroy") return;
                sceneGraph->moveEntity(rescued, sceneGraph->GetRoot());
                expected.push_back(hierarchy.createEntity("MadeInOnDestroy", parentHandle));
            };
        }
        SUBCASE("deletes the entity itself")
        {
            expected.push_back(services::internal::toHandle(rescued.getHandle()));
            provider.script = [&](const std::string& method, uint64_t)
            {
                if (method == "onDestroy") CHECK(deleteParent());
            };
        }
        CHECK(deleteParent());

        // Each that goes is announced once, and nothing else is.
        CHECK(provider.count("onDestroy", ID) == 1);
        CHECK(deleted.size() == expected.size());
        for (const services::EntityHandle entity : expected)
        {
            CHECK(std::count(deleted.begin(), deleted.end(), entity) == 1);
            CHECK_FALSE(scene::EntityRegistry::getRegistry().valid(services::internal::fromHandle(entity)));
        }
        CHECK(rescued.isAlive() == rescues);

        provider.script = nullptr;
        dispatcher.clear();
        sceneGraph->clearScene();
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("a script that an onDestroy brings into the deleted entity ends with it")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        service.registerEventHandlers();
        services::HierarchyService hierarchy(sceneGraph);
        hierarchy.registerEventHandlers(dispatcher);
        services::EntityStateService state(sceneGraph);
        state.registerEventHandlers(dispatcher);

        constexpr uint64_t FIRST_ID = 1448040;
        auto parent = makeScriptedEntity("DeletedParent", FIRST_ID, /*enabled*/ true, /*started*/ true);
        sceneGraph->addChild(sceneGraph->GetRoot(), parent);
        int announced = 0;
        const events::ScopedSubscription listener(dispatcher.subscribe<events::scene::EntityDeletedNotification>(
            [&announced](const events::scene::EntityDeletedNotification&) { ++announced; }));

        // Every onDestroy moves the next running unit into the entity that goes.
        std::vector<entt::entity> units{parent.getHandle()};
        size_t wanted = 0;
        provider.script = [&](const std::string& method, uint64_t)
        {
            if (method != "onDestroy" || units.size() == wanted) return;
            auto unit = makeScriptedEntity("Unit", FIRST_ID + units.size(), /*enabled*/ true, /*started*/ true);
            units.push_back(unit.getHandle());
            sceneGraph->addChild(parent, unit);
        };
        size_t ended = 0;
        SUBCASE("three of them")
        {
            wanted = 3;
            ended = 3;
        }
        SUBCASE("without end: the delete gives up, and the last one goes without onDestroy")
        {
            wanted = 1000;
            ended = 32;
        }
        events::scene::DeleteEntityCommand command;
        command.entity = services::internal::toHandle(parent.getHandle());
        CHECK(dispatcher.execute(command));

        CHECK(units.size() == std::min(wanted, ended + 1));
        for (size_t i = 0; i < units.size(); ++i)
        {
            CAPTURE(i);
            CHECK(provider.count("onDestroy", FIRST_ID + i) == (i < ended ? 1 : 0));
            CHECK_FALSE(scene::EntityRegistry::getRegistry().valid(units[i]));
        }
        CHECK(announced == static_cast<int>(units.size()));

        provider.script = nullptr;
        dispatcher.clear();
        sceneGraph->clearScene();
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("a script may destroy its own entity in every hook")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        service.registerEventHandlers();
        services::HierarchyService hierarchy(sceneGraph);
        hierarchy.registerEventHandlers(dispatcher);
        services::EntityStateService state(sceneGraph);
        state.registerEventHandlers(dispatcher);

        // Two scripts on each of three entities; the first script of the middle one destroys its entity.
        constexpr uint64_t FIRST = 1448040;
        constexpr uint64_t DESTROYER = FIRST + 2;
        constexpr uint64_t BESIDE = FIRST + 3;
        std::vector<scene::Entity> entities;
        for (uint64_t i = 0; i < 3; ++i)
        {
            auto entity = makeScriptedEntity("SelfDestroy" + std::to_string(i), FIRST + 2 * i, true, true);
            auto& scripts = entity.getComponent<components::ScriptComponent>().scripts;
            scripts.push_back(scripts[0]);
            scripts[1].scriptPath += "/second";
            scripts[1].instanceId = FIRST + 2 * i + 1;
            for (auto& entry : scripts)
                entry.playbackState = services::ScriptPlaybackState::Playing;
            sceneGraph->addChild(sceneGraph->GetRoot(), entity);
            entities.push_back(entity);
        }
        const services::EntityHandle doomed = services::internal::toHandle(entities[1].getHandle());
        auto& destroyer = entities[1].getComponent<components::ScriptComponent>().scripts[0];
        const auto destroyEntityOf = [&dispatcher](services::EntityHandle entity)
        {
            events::scene::DeleteEntityCommand command;
            command.entity = entity;
            dispatcher.execute(command);
        };

        std::string hook;
        std::function<void()> run;
        bool destroyerStarted = true; // a script that has not finished onStart gets no onDestroy
        SUBCASE("onStart of a loaded script")
        {
            hook = "onStart";
            destroyer.instanceId = 0;
            destroyer.started = false;
            destroyer.playbackState = services::ScriptPlaybackState::Stopped;
            destroyer.scriptPath = "C:/VertexForgeTest/Script.mt"; // a relative path would ask for the project
            provider.loadAs = DESTROYER;
            destroyerStarted = false;
            run = [&] { service.updateScripts(0.016f); };
        }
        SUBCASE("onStart of a stopped script")
        {
            hook = "onStart";
            destroyer.started = false;
            destroyer.playbackState = services::ScriptPlaybackState::Stopped;
            destroyerStarted = false;
            run = [&] { service.updateScripts(0.016f); };
        }
        SUBCASE("onEnable")
        {
            hook = "onEnable";
            destroyer.started = false;
            run = [&] { service.updateScripts(0.016f); };
        }
        SUBCASE("onUpdate")
        {
            hook = "onUpdate";
            run = [&] { service.updateScripts(0.016f); };
        }
        SUBCASE("onFixedUpdate")
        {
            hook = "onFixedUpdate";
            run = [&] { service.fixedUpdateScripts(0.02f); };
        }
        SUBCASE("onLateUpdate")
        {
            hook = "onLateUpdate";
            run = [&] { service.lateUpdateScripts(0.016f); };
        }
        SUBCASE("onDestroy of a delete")
        {
            hook = "onDestroy";
            run = [&] { destroyEntityOf(doomed); };
        }
        SUBCASE("onDisable at Stop")
        {
            hook = "onDisable";
            run = [&] { service.stopAllScripts(); };
        }
        SUBCASE("onDestroy at Stop")
        {
            hook = "onDestroy";
            run = [&] { service.stopAllScripts(); };
        }
        CAPTURE(hook);
        int destroyed = 0;
        provider.script = [&](const std::string& method, uint64_t id)
        {
            if (method != hook || id != DESTROYER) return;
            REQUIRE(++destroyed == 1);
            destroyEntityOf(doomed);
        };
        run();

        CHECK(destroyed == 1);
        CHECK_FALSE(entities[1].isAlive());
        CHECK(entities[0].isAlive());
        CHECK(entities[2].isAlive());
        CHECK(provider.count("onDestroy", DESTROYER) == (destroyerStarted ? 1 : 0));
        CHECK(provider.count("onDestroy", BESIDE) == 1);
        // Nothing is called on a script after its end.
        for (const uint64_t id : {DESTROYER, BESIDE})
        {
            const int end = provider.indexOf(id == BESIDE || destroyerStarted ? "onDestroy" : "unload", id);
            REQUIRE(end >= 0);
            for (size_t i = static_cast<size_t>(end) + 1; i < provider.calls.size(); ++i)
                CHECK((provider.calls[i].instanceId != id || provider.calls[i].method == "unload"));
        }
        // The hook still reaches the scripts of the other entities, but for the delete, which is not theirs.
        const bool atStop = provider.count("onDisable", FIRST) == 1;
        for (const uint64_t id : {FIRST, FIRST + 1, FIRST + 4, FIRST + 5})
        {
            CAPTURE(id);
            if (hook == "onUpdate" || hook == "onFixedUpdate" || hook == "onLateUpdate" || hook == "onDisable")
                CHECK(provider.count(hook, id) == 1);
            CHECK(provider.count("onDestroy", id) == (atStop ? 1 : 0));
        }

        provider.script = nullptr;
        dispatcher.clear();
        destroyEntity(entities[0]);
        destroyEntity(entities[2]);
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("a script that is detached in its onDisable at Stop ends once, and so does the one beside it")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        constexpr uint64_t DETACHED = 1448060;
        constexpr uint64_t BESIDE = DETACHED + 1;
        auto entity = makeScriptedEntity("DetachedAtStop", DETACHED, true, true);
        auto& scripts = entity.getComponent<components::ScriptComponent>().scripts;
        const std::string path = scripts[0].scriptPath;
        scripts.push_back(scripts[0]);
        scripts[1].scriptPath += "/second";
        scripts[1].instanceId = BESIDE;
        provider.script = [&](const std::string& method, uint64_t id)
        {
            if (method == "onDisable" && id == DETACHED)
                service.detachScript(services::internal::toHandle(entity.getHandle()), path);
        };

        service.stopAllScripts();
        for (const uint64_t id : {DETACHED, BESIDE})
        {
            CAPTURE(id);
            CHECK(provider.count("onDisable", id) == 1);
            CHECK(provider.count("onDestroy", id) == 1);
        }
        destroyEntity(entity);
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("the scripts of an entity that goes away without a delete are unloaded, after a pending scene load")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        constexpr uint64_t ID = 1448050;
        auto entity = makeScriptedEntity("OfTheOldScene", ID, true, true);

        SUBCASE("a scene load waits: the old scripts hear of it first")
        {
            bool pending = true;
            dispatcher.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
                [&pending](const events::scene::IsSceneLoadPendingQuery&) { return pending; });
            destroyEntity(entity);
            service.updateScripts(0.016f);
            CHECK(provider.count("unload", ID) == 0);
            pending = false;
            service.updateScripts(0.016f);
            CHECK(provider.count("unload", ID) == 1);
        }
        SUBCASE("no scene service")
        {
            destroyEntity(entity);
            CHECK(provider.count("unload", ID) == 0); // not inside the registry's own destroy
            service.updateScripts(0.016f);
            CHECK(provider.count("unload", ID) == 1);
        }
        service.updateScripts(0.016f);
        CHECK(provider.count("unload", ID) == 1);
        CHECK(provider.count("onDestroy", ID) == 0);

        // Stop starts the instance ids again: an id from before it must not end a new script.
        auto beforeStop = makeScriptedEntity("BeforeStop", ID + 1, true, true);
        destroyEntity(beforeStop);
        service.stopAllScripts();
        service.updateScripts(0.016f);
        CHECK(provider.count("unload", ID + 1) == 0);

        dispatcher.clear();
        destroyEntity(sceneGraph->GetRoot());
    }

    // The bridge in Core turns the two notifications into onDamageReceived and onDestroyed. Tests does not link Core,
    // so subscribers stand in for it.
    TEST_CASE("the last hit reaches a script as damage, then as destroyed, and only then it ends")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.clear();
        services::ScriptingServiceImpl service(&provider, sceneGraph);
        service.registerEventHandlers();
        services::HierarchyService hierarchy(sceneGraph);
        hierarchy.registerEventHandlers(dispatcher);
        services::EntityStateService state(sceneGraph);
        state.registerEventHandlers(dispatcher);
        dispatcher.registerCommandHandler<events::physics::RemoveRigidBodyCommand>(
            [](const events::physics::RemoveRigidBodyCommand&) {});
        services::DestructionServiceImpl destruction;
        destruction.registerEventHandlers();

        const uint64_t ID = 1448030;
        auto entity = makeScriptedEntity("BreaksWithAScript", ID, /*enabled*/ true, /*started*/ true);
        entity.addComponent<components::DestructibleComponent>();
        sceneGraph->addChild(sceneGraph->GetRoot(), entity);
        const services::EntityHandle handle = services::internal::toHandle(entity.getHandle());

        events::destruction::ApplyDamageCommand hit;
        hit.entity = handle;
        hit.amount = 1000.0f;

        std::function<void()> react = [] {};
        std::optional<scene::Entity> loaded;
        int ends = 1;
        SUBCASE("the script does nothing") {}
        SUBCASE("the script destroys its entity")
        {
            react = [&]
            {
                events::scene::DeleteEntityCommand command;
                command.entity = handle;
                CHECK(dispatcher.execute(command));
            };
        }
        SUBCASE("the script damages and breaks it again")
        {
            react = [&]
            {
                dispatcher.execute(hit);
                events::destruction::TriggerDestructionCommand command;
                command.entity = handle;
                dispatcher.execute(command);
            };
        }
        SUBCASE("the script repairs its entity and breaks it again")
        {
            react = [&]
            {
                auto& destructible = entity.getComponent<components::DestructibleComponent>();
                destructible.isDestroyed = false; // as Destruction.repair
                destructible.currentHealth = destructible.maxHealth;
                events::destruction::TriggerDestructionCommand command;
                command.entity = handle;
                dispatcher.execute(command);
            };
        }
        SUBCASE("the script loads another scene")
        {
            react = [&]
            {
                sceneGraph->clearScene();
                dispatcher.publish(events::scene::SceneClearedNotification{});
                loaded = scene::Entity("OfTheNextScene");
                sceneGraph->addChild(sceneGraph->GetRoot(), *loaded);
            };
            ends = 0; // clearing a scene ends no script
        }

        bool hadScript = false;
        bool wasActive = true;
        events::ScopedSubscription damaged(dispatcher.subscribe<events::destruction::DamageAppliedNotification>(
            [&](const events::destruction::DamageAppliedNotification&)
            {
                provider.calls.push_back({"onDamageReceived", ID, 0.0f});
            }));
        events::ScopedSubscription destroyed(dispatcher.subscribe<events::destruction::DestructionTriggeredNotification>(
            [&](const events::destruction::DestructionTriggeredNotification& n)
            {
                CHECK(n.entity.id == handle.id);
                hadScript = entity.isAlive() && entity.hasComponent<components::ScriptComponent>();
                wasActive = hadScript && entity.getComponent<components::NameComponent>().isActive;
                provider.calls.push_back({"onDestroyed", ID, 0.0f});
                react();
            }));

        dispatcher.execute(hit);
        CHECK(hadScript);
        CHECK_FALSE(wasActive); // hidden already: its pieces take its place
        CHECK_FALSE(entity.isAlive());
        CHECK((!loaded || loaded->isAlive()));

        std::vector<std::string> expected{"onDamageReceived", "onDestroyed"};
        for (int i = 0; i < ends; ++i)
            expected.insert(expected.end(), {"onDestroy", "unload"});
        std::vector<std::string> methods;
        for (const Recorded& call : provider.calls)
            methods.push_back(call.method);
        CHECK((methods == expected));

        dispatcher.clear();
        if (loaded) destroyEntity(*loaded);
        destroyEntity(sceneGraph->GetRoot());
    }

    TEST_CASE("onUpdate precedes onLateUpdate when both run within a frame")
    {
        MockScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t ID = 1448010;
        // started=true + instanceId!=0 means updateScripts skips the load/start branches and goes
        // straight to callOnUpdate (no real interpreter needed).
        auto e = makeScriptedEntity("UpdateThenLate", ID, /*enabled*/ true, /*started*/ true);

        service.updateScripts(0.02f);       // ClearConsumedActionsCommand is try/catch-guarded with no handlers
        service.lateUpdateScripts(0.02f);

        const int updIdx = provider.indexOf("onUpdate", ID);
        const int lateIdx = provider.indexOf("onLateUpdate", ID);
        REQUIRE(updIdx >= 0);
        REQUIRE(lateIdx >= 0);
        CHECK(updIdx < lateIdx);

        destroyEntity(e);
    }
}
