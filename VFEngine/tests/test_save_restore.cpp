#include <doctest.h>

// VK-1726: LoadGame restores each script's saved @Saveable state when its instance is created, BEFORE its onStart.
// It used to restore on SceneLoadingCompletedNotification, when the new scene's instances did not exist yet
// (ScriptingServiceImpl::updateScripts creates them later), so nothing was ever restored and the load still
// reported success. These CPU-only cases drive the real ScriptingServiceImpl and SaveService with a mock provider
// and publish the scene notifications ScenePersistenceService would.

#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <components/Components.hpp>

#include <events/EventDispatcher.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/project/ProjectEvents.hpp>
#include <events/save/SaveEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <impl/save/SaveService.hpp>
#include <impl/scripting/ScriptingServiceImpl.hpp>
#include <providers/scripting/IScriptingProvider.hpp>
#include <serialization/SceneSerialization.hpp>
#include <time/Timer.hpp>

#include <any>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    struct Call
    {
        std::string method;
        uint64_t instanceId;
        std::string argument;
    };

    // Records loadScript / setInstanceState / playVFX (which runs onStart). The class name of a script is the
    // text after "test://" in its path.
    class RestoreMockProvider : public services::IScriptingProvider
    {
    public:
        std::vector<Call> calls;
        std::map<uint64_t, std::string> classNames;
        uint64_t nextInstanceId = 1726000;

        int indexOf(const std::string& method, uint64_t id) const
        {
            for (int i = 0; i < static_cast<int>(calls.size()); ++i)
                if (calls[i].method == method && calls[i].instanceId == id) return i;
            return -1;
        }
        const Call* find(const std::string& method, uint64_t id) const
        {
            const int i = indexOf(method, id);
            return i < 0 ? nullptr : &calls[static_cast<size_t>(i)];
        }

        std::optional<services::ScriptInstanceInfo> loadScript(const std::string& path, services::EntityHandle) override
        {
            services::ScriptInstanceInfo info;
            info.instanceId = nextInstanceId++;
            const std::string prefix = "test://";
            info.className = path.rfind(prefix, 0) == 0 ? path.substr(prefix.size()) : path;
            info.scriptPath = path;
            classNames[info.instanceId] = info.className;
            calls.push_back({"load", info.instanceId, path});
            return info;
        }
        bool setInstanceState(uint64_t id, const std::string& state) override
        {
            calls.push_back({"setState", id, state});
            return true;
        }
        void playVFX(uint64_t id) override { calls.push_back({"onStart", id, {}}); }
        std::string getInstanceClassName(uint64_t id) const override
        {
            const auto it = classNames.find(id);
            return it == classNames.end() ? std::string() : it->second;
        }

        // --- everything else: trivial stubs ---
        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }
        services::ScriptBuildResult buildScripts(const std::string&) override { return {}; }
        void cleanScripts(const std::string&) override {}
        bool isCompiled() const override { return true; }
        bool loadCompiledScripts(const std::string&) override { return true; }
        void unloadScript(uint64_t) override {}
        void unloadAllScripts() override {}
        bool isScriptLoaded(uint64_t) const override { return true; }
        void callOnStart(uint64_t) override {}
        void callOnUpdate(uint64_t, float) override {}
        void callOnLateUpdate(uint64_t, float) override {}
        void callOnFixedUpdate(uint64_t, float) override {}
        void callOnEnable(uint64_t) override {}
        void callOnDisable(uint64_t) override {}
        void callOnDestroy(uint64_t) override {}
        void tickCoroutines(float) override {}
        void tickFixedUpdateCoroutines() override {}
        std::string callMethodWithReturn(uint64_t, const std::string&, const std::vector<std::any>&) override { return {}; }
        bool hasMethod(uint64_t, const std::string&, size_t) const override { return false; }
        void setInstancePriority(uint64_t, int) override {}
        std::optional<services::ScriptError> getLastError() const override { return std::nullopt; }
        void clearError() override {}
        void setScriptLibraryPath(const std::string&) override {}
        void startDebugServer(int) override {}
        void stopDebugServer() override {}
        bool isDebuggerActive() const override { return false; }
        void registerPluginNativeFunction(const std::string&, std::any) override {}
        void unregisterPluginNativeFunction(const std::string&) override {}
        std::string getInstanceState(uint64_t) override { return {}; }
        bool isSaveableInstance(uint64_t) const override { return false; }
        std::vector<uint64_t> getAllInstanceIds() const override { return {}; }
        services::EntityHandle getInstanceEntity(uint64_t) const override { return services::EntityHandle::invalid(); }
        std::string getInstanceScriptPath(uint64_t) const override { return {}; }
    };

    const std::wstring kHebrewWide = L"שמירה";

    std::string textOf(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    }

    void setWritable(const fs::path& path, bool writable)
    {
        fs::permissions(path, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                        writable ? fs::perm_options::add : fs::perm_options::remove);
    }

    struct SavedState
    {
        uint64_t entityUUID;
        std::string className;
        std::string state;
    };

    // The dispatcher (cleared at both ends), a slot on disk, the stubbed scene and project events, the services.
    struct RestoreFixture
    {
        struct DispatcherReset
        {
            DispatcherReset() { events::EventDispatcher::instance().clear(); }
            ~DispatcherReset() { events::EventDispatcher::instance().clear(); }
        } dispatcherReset;

        fs::path root;
        std::vector<std::string> loadedScenes;  // what LoadSceneCommand received, spelled as SaveService spells it
        std::vector<events::save::LoadGameCompletedNotification> completions;
        std::vector<events::save::SaveGameCompletedNotification> savesDone;
        events::ScopedSubscription completionSubscription;
        events::ScopedSubscription savedSubscription;

        RestoreMockProvider provider;
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        std::unique_ptr<services::ScriptingServiceImpl> scripting;
        std::unique_ptr<services::SaveService> saves;
        std::vector<scene::Entity> entities;

        explicit RestoreFixture(const std::wstring& name)
        {
            scene::EntityRegistry::init(); // SaveService finds the billboards of a slot by UUID
            root = fs::temp_directory_path() / (L"VertexForge_SaveRestore_" + name + L"_" + kHebrewWide);
            std::error_code ec;
            fs::remove_all(root, ec);

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.registerCommandHandler<events::scene::LoadSceneCommand>(
                [this](const events::scene::LoadSceneCommand& cmd)
                {
                    loadedScenes.push_back(cmd.filePath);
                    return true;
                });
            // ScriptingServiceImpl::updateScripts asks for the project to resolve a relative script path.
            dispatcher.registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    return std::nullopt;
                });
            completionSubscription = events::ScopedSubscription(
                dispatcher.subscribe<events::save::LoadGameCompletedNotification>(
                    [this](const events::save::LoadGameCompletedNotification& n) { completions.push_back(n); }));
            savedSubscription = events::ScopedSubscription(
                dispatcher.subscribe<events::save::SaveGameCompletedNotification>(
                    [this](const events::save::SaveGameCompletedNotification& n) { savesDone.push_back(n); }));

            scripting = std::make_unique<services::ScriptingServiceImpl>(&provider, sceneGraph);
            saves = std::make_unique<services::SaveService>(sceneGraph, &provider, root);
            saves->registerEventHandlers(dispatcher);
        }

        ~RestoreFixture()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (scene::Entity& e : entities)
            {
                if (registry.valid(e.getHandle()))
                    registry.destroy(e.getHandle());
            }
            saves.reset();
            scripting.reset();
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        fs::path slotFolder(const std::string& slot) const { return root / L"saves" / fs::path(slot); }

        std::vector<std::string> dataFolders(const std::string& slot) const
        {
            std::vector<std::string> names;
            for (const auto& entry : fs::directory_iterator(slotFolder(slot)))
                if (entry.is_directory()) names.push_back(entry.path().filename().string());
            return names;
        }

        void writeSlot(const std::string& slot, const std::vector<SavedState>& states, const std::string* rawScripts = nullptr)
        {
            const fs::path dataDir = slotFolder(slot) / L"data1";
            fs::create_directories(dataDir);
            std::ofstream(slotFolder(slot) / L"metadata.json") << R"({"slotName": "slot1", "data": "data1"})";
            std::ofstream(dataDir / L"scene.vfScene") << "{}";
            std::string text;
            if (rawScripts)
            {
                text = *rawScripts;
            }
            else
            {
                text = "{\"version\": 1, \"instances\": [";
                for (size_t i = 0; i < states.size(); ++i)
                {
                    if (i) text += ",";
                    text += "{\"entityUUID\": " + std::to_string(states[i].entityUUID) + ", \"className\": \"" +
                            states[i].className + "\", \"scriptPath\": \"test://" + states[i].className +
                            "\", \"state\": \"" + states[i].state + "\"}";
                }
                text += "]}";
            }
            std::ofstream(dataDir / L"scripts.json") << text;
        }

        // An entity with one not-yet-loaded script, as a freshly loaded scene has it.
        uint64_t addScriptedEntity(const std::string& name, uint64_t uuid, const std::string& className)
        {
            scene::Entity e(name);
            e.getComponent<components::UUIDComponent>() = components::UUIDComponent(uuid);
            auto& sc = e.addComponent<components::ScriptComponent>();
            components::ScriptEntry entry;
            entry.scriptPath = "test://" + className;
            entry.enabled = true;
            sc.scripts.push_back(entry);
            entities.push_back(e);
            return uuid;
        }

        uint64_t instanceOf(const std::string& className) const
        {
            for (const auto& [id, name] : provider.classNames)
                if (name == className) return id;
            return 0;
        }

        void publishCleared() { events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{}); }
        // ScenePersistenceService::finishLoad passes the path it was asked to load on unchanged.
        void publishCompleted(bool success)
        {
            REQUIRE_FALSE(loadedScenes.empty());
            events::scene::SceneLoadingCompletedNotification n;
            n.scenePath = loadedScenes.back();
            n.success = success;
            events::EventDispatcher::instance().publish(n);
        }
    };
}

TEST_SUITE("SaveRestore")
{
    TEST_CASE("a saved state is applied when its instance is created, before onStart")
    {
        RestoreFixture f(L"BeforeStart");
        f.writeSlot("slot1", {{17260001, "PlayerState", "{\\\"health\\\":42}"}});

        REQUIRE(f.saves->loadGame("slot1"));
        REQUIRE(f.loadedScenes.size() == 1);
        CHECK(fs::path(f.loadedScenes[0]).lexically_normal() ==
              (f.slotFolder("slot1") / L"data1" / L"scene.vfScene").lexically_normal());
        CHECK(f.completions.empty());

        // The editor's order: the scene loads whole, then the next script pass creates the instances.
        f.publishCleared();
        f.addScriptedEntity("Player", 17260001, "PlayerState");
        f.publishCompleted(true);
        CHECK(f.completions.empty());

        f.scripting->updateScripts(0.016f);

        const uint64_t id = f.instanceOf("PlayerState");
        REQUIRE(id != 0);
        const int setIndex = f.provider.indexOf("setState", id);
        const int startIndex = f.provider.indexOf("onStart", id);
        REQUIRE(setIndex >= 0);
        REQUIRE(startIndex >= 0);
        CHECK(setIndex < startIndex);
        CHECK(f.provider.find("setState", id)->argument == "{\"health\":42}");

        REQUIRE(f.completions.size() == 1);
        CHECK(f.completions[0].slotName == "slot1");
        CHECK(f.completions[0].success);
    }

    TEST_CASE("instances created while the scene still loads get their state too (the Runtime's incremental load)")
    {
        RestoreFixture f(L"Incremental");
        f.writeSlot("slot1", {{17260002, "Inventory", "{}"}});
        REQUIRE(f.saves->loadGame("slot1"));

        f.publishCleared();
        f.addScriptedEntity("Bag", 17260002, "Inventory");
        f.scripting->updateScripts(0.016f);  // a pass during the load: no completion yet
        CHECK(f.completions.empty());
        const uint64_t id = f.instanceOf("Inventory");
        REQUIRE(id != 0);
        CHECK(f.provider.indexOf("setState", id) >= 0);

        f.publishCompleted(true);
        f.scripting->updateScripts(0.016f);
        REQUIRE(f.completions.size() == 1);
        CHECK(f.completions[0].success);
    }

    TEST_CASE("an instance of the old scene, created before the slot's load cleared it, is left alone")
    {
        RestoreFixture f(L"OldScene");
        f.writeSlot("slot1", {{17260003, "Door", "{}"}});
        REQUIRE(f.saves->loadGame("slot1"));

        // Same UUID as the saved one, but the old scene's (the slot was saved from this scene).
        f.addScriptedEntity("OldDoor", 17260003, "Door");
        f.scripting->updateScripts(0.016f);
        const uint64_t oldId = f.instanceOf("Door");
        REQUIRE(oldId != 0);
        CHECK(f.provider.indexOf("setState", oldId) == -1);
    }

    TEST_CASE("nothing matched: the load reports a failure")
    {
        RestoreFixture f(L"Mismatch");
        f.writeSlot("slot1", {{17260004, "RenamedClass", "{}"}});
        REQUIRE(f.saves->loadGame("slot1"));

        f.publishCleared();
        f.addScriptedEntity("Player", 17260004, "PlayerState");
        f.publishCompleted(true);
        f.scripting->updateScripts(0.016f);

        REQUIRE(f.completions.size() == 1);
        CHECK_FALSE(f.completions[0].success);
        CHECK(f.completions[0].errorMessage.find("none of the 1 saved script states") != std::string::npos);
    }

    TEST_CASE("a slot without saved script states loads successfully")
    {
        RestoreFixture f(L"Empty");
        f.writeSlot("slot1", {});
        REQUIRE(f.saves->loadGame("slot1"));
        f.publishCleared();
        f.publishCompleted(true);
        f.scripting->updateScripts(0.016f);
        REQUIRE(f.completions.size() == 1);
        CHECK(f.completions[0].success);
    }

    TEST_CASE("a failed scene load, another load or the end of Play mode fails the pending load")
    {
        {
            RestoreFixture f(L"SceneFailed");
            f.writeSlot("slot1", {{1, "A", "{}"}});
            REQUIRE(f.saves->loadGame("slot1"));
            f.publishCleared();
            f.publishCompleted(false);
            REQUIRE(f.completions.size() == 1);
            CHECK_FALSE(f.completions[0].success);
        }
        {
            RestoreFixture f(L"Replaced");
            f.writeSlot("slot1", {{1, "A", "{}"}});
            REQUIRE(f.saves->loadGame("slot1"));
            events::scene::SceneLoadingStartedNotification other;
            other.scenePath = "Assets/scenes/Menu.vfScene";
            events::EventDispatcher::instance().publish(other);
            REQUIRE(f.completions.size() == 1);
            CHECK_FALSE(f.completions[0].success);
            CHECK(f.completions[0].errorMessage.find("Menu.vfScene") != std::string::npos);
        }
        {
            RestoreFixture f(L"PlayEnded");
            f.writeSlot("slot1", {{1, "A", "{}"}});
            REQUIRE(f.saves->loadGame("slot1"));
            events::editor::EditorModeChangedNotification stop;
            stop.previousMode = services::EditorMode::Play;
            stop.currentMode = services::EditorMode::Edit;
            events::EventDispatcher::instance().publish(stop);
            REQUIRE(f.completions.size() == 1);
            CHECK_FALSE(f.completions[0].success);

            // The Stop's snapshot restore that follows runs no stray restore.
            f.publishCleared();
            f.addScriptedEntity("A", 1, "A");
            f.scripting->updateScripts(0.016f);
            CHECK(f.provider.indexOf("setState", f.instanceOf("A")) == -1);
            CHECK(f.completions.size() == 1);
        }
    }

    TEST_CASE("leftover states go to matching scripts that start later in the scene")
    {
        RestoreFixture f(L"Leftovers");
        f.writeSlot("slot1", {{17260005, "Player", "{\\\"x\\\":1}"}, {17260006, "Chest", "{\\\"open\\\":true}"}});
        REQUIRE(f.saves->loadGame("slot1"));

        f.publishCleared();
        f.addScriptedEntity("Player", 17260005, "Player");
        f.publishCompleted(true);
        f.scripting->updateScripts(0.016f);
        REQUIRE(f.completions.size() == 1);
        CHECK(f.completions[0].success);

        // The chest's entity is spawned later (or activated): its state still arrives, before its onStart.
        f.addScriptedEntity("Chest", 17260006, "Chest");
        f.scripting->updateScripts(0.016f);
        const uint64_t chest = f.instanceOf("Chest");
        REQUIRE(chest != 0);
        REQUIRE(f.provider.find("setState", chest) != nullptr);
        CHECK(f.provider.find("setState", chest)->argument == "{\"open\":true}");
        CHECK(f.provider.indexOf("setState", chest) < f.provider.indexOf("onStart", chest));
        CHECK(f.completions.size() == 1);
    }

    TEST_CASE("leftover states reach the scripts of an additive scene that the game loads after the slot")
    {
        RestoreFixture f(L"Additive");
        fs::create_directories(f.root);
        const auto utf8 = (f.root / L"Annex.vfScene").u8string();
        const std::string file(utf8.begin(), utf8.end());
        scene::Entity house("House");
        f.sceneGraph->addChild(f.sceneGraph->GetRoot(), house);
        f.addScriptedEntity("Door", 17260041, "Door");
        f.sceneGraph->addChild(house, f.entities.back());
        REQUIRE(serialization::SceneSerialization::saveScene(*f.sceneGraph, file));

        f.writeSlot("slot1", {{17260005, "Player", "{\\\"x\\\":1}"}, {17260041, "Door", "{\\\"open\\\":true}"}});
        REQUIRE(f.saves->loadGame("slot1"));
        f.sceneGraph->clearScene();
        f.publishCleared();
        f.addScriptedEntity("Player", 17260005, "Player");
        f.publishCompleted(true);
        f.scripting->updateScripts(0.016f);

        scene::Entity container("Annex");
        f.sceneGraph->addChild(f.sceneGraph->GetRoot(), container);
        REQUIRE(serialization::SceneSerialization::loadSceneAdditive(file, *f.sceneGraph, container));
        const entt::entity door = scene::EntityRegistry::findByUUID(17260041);
        REQUIRE(door != entt::null);
        scene::EntityRegistry::getRegistry().get<components::ScriptComponent>(door).scripts.at(0).scriptPath =
            "test://Door"; // a file holds asset ids, this script is no asset
        f.scripting->updateScripts(0.016f);
        const Call* state = f.provider.find("setState", f.instanceOf("Door"));
        REQUIRE(state != nullptr);
        CHECK(state->argument == "{\"open\":true}");
        f.sceneGraph->clearScene();
    }

    TEST_CASE("VK-1932: a slot stores how long a billboard has animated, on any clock")
    {
        RestoreFixture f(L"Billboards");
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto addBillboard = [&](uint64_t uuid)
        {
            scene::Entity e("Billboard");
            e.addOrReplaceComponent<components::UUIDComponent>(components::UUIDComponent(uuid));
            e.addComponent<components::BillboardComponent>();
            f.entities.push_back(e);
            return e.getHandle();
        };
        const auto startOf = [&](entt::entity e) { return registry.get<components::BillboardComponent>(e).animStartTime; };
        const double savedClock = engineTime::Timer::getShaderTime();
        engineTime::Timer::restoreShaderTime(500.0);

        const entt::entity running = addBillboard(17260021);
        const entt::entity waiting = addBillboard(17260022);
        registry.get<components::BillboardComponent>(running).animStartTime = 497.5f;
        REQUIRE(f.saves->saveGame("slot1"));

        // The next process: its clock starts again, and the load creates both billboards without a start.
        engineTime::Timer::restoreShaderTime(1.0);
        registry.get<components::BillboardComponent>(running).animStartTime.reset();
        REQUIRE(f.saves->loadGame("slot1"));
        f.publishCleared();
        f.publishCompleted(true);
        REQUIRE(startOf(running).has_value());
        CHECK(*startOf(running) == doctest::Approx(-1.5f)); // 2.5 s of it have been seen
        CHECK_FALSE(startOf(waiting).has_value());

        engineTime::Timer::restoreShaderTime(savedClock);
    }

    TEST_CASE("VK-1932: a bad billboard entry is skipped, the others and the script states are restored")
    {
        RestoreFixture f(L"BadBillboards");
        scene::Entity e("Billboard");
        e.addOrReplaceComponent<components::UUIDComponent>(components::UUIDComponent(17260031));
        e.addComponent<components::BillboardComponent>();
        f.entities.push_back(e);

        const std::string scripts = R"({"version": 1, "instances": [], "billboards": [
            7, {"entityUUID": 0, "elapsed": 1.0}, {"entityUUID": "x", "elapsed": 1.0}, {"entityUUID": 17260031},
            {"entityUUID": 17260031, "elapsed": "long"}, {"entityUUID": 17260099, "elapsed": 1.0},
            {"entityUUID": 17260031, "elapsed": 2.0}, {"entityUUID": 17260031, "elapsed": -4.0}]})";
        f.writeSlot("slot1", {}, &scripts);
        REQUIRE(f.saves->loadGame("slot1"));
        f.publishCleared();
        f.publishCompleted(true);

        const auto start = e.getComponent<components::BillboardComponent>().animStartTime;
        REQUIRE(start.has_value());
        CHECK(*start == doctest::Approx(engineTime::Timer::getShaderTime() - 2.0));
        f.scripting->updateScripts(0.016f);
        REQUIRE(f.completions.size() == 1);
        CHECK(f.completions[0].success);
    }

    TEST_CASE("VK-1938: a save replaces metadata.json whole")
    {
        RestoreFixture f(L"Atomic");
        REQUIRE(f.saves->saveGame("slot1"));
        const fs::path metadata = f.slotFolder("slot1") / "metadata.json";

        std::ofstream(metadata) << "old";
        const fs::path secondName = f.root / "metadata.json"; // shows what a save does to the old file
        fs::create_hard_link(metadata, secondName);
        REQUIRE(f.saves->saveGame("slot1"));
        CHECK(textOf(metadata).find("\r\n}") != std::string::npos);
        CHECK(textOf(secondName) == "old");
        CHECK(textOf(f.slotFolder("slot1") / f.dataFolders("slot1").at(0) / "scripts.json").find("\r\n}") !=
              std::string::npos);
    }

    TEST_CASE("VK-1974: a save that fails keeps the slot's old save")
    {
        RestoreFixture f(L"Failed");
        REQUIRE(f.saves->saveGame("slot1"));
        REQUIRE(f.dataFolders("slot1") == std::vector<std::string>{"data1"});
        const fs::path metadata = f.slotFolder("slot1") / "metadata.json";
        const std::string scene = textOf(f.slotFolder("slot1") / "data1" / "scene.vfScene");
        const std::string scripts = textOf(f.slotFolder("slot1") / "data1" / "scripts.json");
        REQUIRE_FALSE(scene.empty());
        f.savesDone.clear();

        f.addScriptedEntity("New", 17260041, "New"); // the next save would write another scene
        setWritable(metadata, false);
        CHECK_FALSE(f.saves->saveGame("slot1"));
        setWritable(metadata, true);

        REQUIRE(f.savesDone.size() == 1);
        CHECK_FALSE(f.savesDone[0].success);
        CHECK(f.savesDone[0].errorMessage.find("metadata.json") != std::string::npos);
        CHECK(f.dataFolders("slot1") == std::vector<std::string>{"data1"});
        CHECK(textOf(f.slotFolder("slot1") / "data1" / "scene.vfScene") == scene);
        CHECK(textOf(f.slotFolder("slot1") / "data1" / "scripts.json") == scripts);
        CHECK(f.saves->loadGame("slot1"));
    }

    TEST_CASE("VK-1974: what a save that was cut off left is not loaded, and the next save removes it")
    {
        RestoreFixture f(L"CutOff");
        f.writeSlot("slot1", {});
        fs::create_directories(f.slotFolder("slot1") / "data2");
        std::ofstream(f.slotFolder("slot1") / "data2" / "scene.vfScene") << "{}";
        fs::create_directories(f.slotFolder("slot1") / "screenshots"); // not a save's folder

        REQUIRE(f.saves->loadGame("slot1"));
        REQUIRE(f.loadedScenes.size() == 1);
        CHECK(fs::path(f.loadedScenes[0]).parent_path().filename() == "data1");
        f.publishCleared();
        f.publishCompleted(true);

        REQUIRE(f.saves->saveGame("slot1"));
        CHECK(f.dataFolders("slot1") == std::vector<std::string>{"data3", "screenshots"});
        REQUIRE(f.saves->loadGame("slot1"));
        CHECK(fs::path(f.loadedScenes.back()).parent_path().filename() == "data3");
    }

    TEST_CASE("VK-1974: a slot without a complete save is refused")
    {
        RestoreFixture f(L"Incomplete");
        f.writeSlot("slot1", {});
        const fs::path metadata = f.slotFolder("slot1") / "metadata.json";

        // The first is a slot of an older version. The others must not reach a path.
        for (const char* text : {R"({"slotName": "slot1"})", R"({"data": "../data1"})", R"({"data": "data"})",
                                 R"({"data": "data1/../data1"})", R"({"data": 1})", "[]", ""})
        {
            CAPTURE(std::string(text));
            std::ofstream(metadata, std::ios::trunc) << text;
            CHECK_FALSE(f.saves->loadGame("slot1"));
        }
        fs::remove(metadata);
        CHECK_FALSE(f.saves->loadGame("slot1"));

        // Every file of a complete save is there, or it is none.
        f.writeSlot("slot1", {});
        fs::remove(f.slotFolder("slot1") / "data1" / "scripts.json");
        CHECK_FALSE(f.saves->loadGame("slot1"));
        f.writeSlot("slot1", {});
        fs::remove(f.slotFolder("slot1") / "data1" / "scene.vfScene");
        CHECK_FALSE(f.saves->loadGame("slot1"));

        CHECK(f.loadedScenes.empty());
        CHECK(f.completions.empty());
    }

    TEST_CASE("VK-1974: saving into a slot that is being loaded keeps the scene that the load needs")
    {
        RestoreFixture f(L"SaveWhileLoading");
        f.writeSlot("slot1", {});
        REQUIRE(f.saves->loadGame("slot1"));

        REQUIRE(f.saves->saveGame("slot1")); // queued
        CHECK(fs::exists(f.loadedScenes[0]));
        f.publishCleared();
        REQUIRE(f.saves->saveGame("slot1")); // loading
        CHECK(fs::exists(f.loadedScenes[0]));

        REQUIRE(f.saves->saveGame("SLOT1")); // the same folder on Windows
        CHECK(fs::exists(f.loadedScenes[0]));

        f.publishCompleted(true);
        REQUIRE(f.saves->saveGame("slot1"));
        CHECK_FALSE(fs::exists(f.loadedScenes[0]));
        CHECK(f.dataFolders("slot1").size() == 1);
    }

    TEST_CASE("an unreadable scripts.json refuses the load and keeps the current scene")
    {
        RestoreFixture f(L"Corrupt");
        // The last two are JSON, but no script states: loading them started the scene with every script reset.
        for (const std::string broken : {"{ not json", "", "null", "[]"})
        {
            CAPTURE(broken);
            f.writeSlot("slot1", {}, &broken);
            CHECK_FALSE(f.saves->loadGame("slot1"));
            CHECK(f.loadedScenes.empty());
            CHECK(f.completions.empty());
        }
    }
}
