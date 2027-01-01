#include <doctest.h>

// VK-1835: a script that throws in onFixedUpdate, onLateUpdate, onEnable or onDisable was silent (the adapter swallowed
// the error), and one that throws in onUpdate logged one line per frame. The adapter now rethrows those five hooks'
// errors, and ScriptingServiceImpl reports them through ScriptErrorReporter: the first error of each instance and hook,
// then only a count at 10, 100, 1000, ... repeats, and the repeats not yet counted when the message changes, when the
// instance is detached or its entity destroyed, or at Stop (before the provider unloads every script and the instance
// ids start again at 1).
// A throwing onDisable no longer skips onDestroy at Stop. The adapter skips an optional hook (onEnable, onDisable,
// onFixedUpdate, onLateUpdate) the script's class does not declare, so a missing one is not an error. The service runs
// here with a mock provider; the adapter and the Runtime's fixed-update guard need the engine, so they are pinned as
// source text.

#include <print/Log.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <components/Components.hpp>

#include <data/EntityConversion.hpp>
#include <impl/scripting/ScriptErrorReporter.hpp>
#include <impl/scripting/ScriptingServiceImpl.hpp>
#include <providers/scripting/IScriptingProvider.hpp>

#include <any>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

namespace
{
    namespace fs = std::filesystem;

    // The log messages written since construction (vfLogScriptError always reaches the console buffer).
    class LogWatch
    {
    public:
        LogWatch()
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstNewSequence = util::logSequenceCounter.load();
        }

        // How many of them contain every needle.
        size_t count(std::initializer_list<std::string_view> needles) const
        {
            size_t found = 0;
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const auto& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstNewSequence && containsAll(entry.message, needles))
                    ++found;
            }
            return found;
        }

        // The sequence number of the first of them that contains every needle.
        std::optional<uint64_t> firstSequence(std::initializer_list<std::string_view> needles) const
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const auto& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstNewSequence && containsAll(entry.message, needles))
                    return entry.sequenceNumber;
            }
            return std::nullopt;
        }

    private:
        static bool containsAll(const std::string& message, std::initializer_list<std::string_view> needles)
        {
            for (std::string_view needle : needles)
            {
                if (message.find(needle) == std::string::npos)
                    return false;
            }
            return true;
        }

        uint64_t firstNewSequence = 0;
    };

    // Counts every hook call per instance; the (instance, hook) pairs in `throwing` throw std::runtime_error(message)
    // the way ScriptingAdapter now rethrows an interpreter error. onStart and onDestroy never throw (their contract).
    // The global EntityRegistry is shared by the whole Tests process, so the checks use instance ids no other test uses.
    class ThrowingScriptingProvider : public services::IScriptingProvider
    {
    public:
        std::set<std::pair<uint64_t, std::string>> throwing;
        std::string message = "boom";
        std::map<std::pair<uint64_t, std::string>, int> calls;
        int fixedCoroutineTicks = 0;
        int unloadAllCalls = 0;
        uint64_t logSequenceAtUnloadAll = 0;

        void throwIn(uint64_t id, const std::string& hook) { throwing.insert({id, hook}); }

        int count(uint64_t id, const std::string& hook) const
        {
            const auto it = calls.find({id, hook});
            return it == calls.end() ? 0 : it->second;
        }

        // --- the hooks the service reports ---
        void callOnUpdate(uint64_t id, float) override { hit(id, "onUpdate"); }
        void callOnFixedUpdate(uint64_t id, float) override { hit(id, "onFixedUpdate"); }
        void callOnLateUpdate(uint64_t id, float) override { hit(id, "onLateUpdate"); }
        void callOnEnable(uint64_t id) override { hit(id, "onEnable"); }
        void callOnDisable(uint64_t id) override { hit(id, "onDisable"); }

        // --- the hooks that log their own errors ---
        void callOnStart(uint64_t id) override { ++calls[{id, "onStart"}]; }
        void callOnDestroy(uint64_t id) override { ++calls[{id, "onDestroy"}]; }

        // --- coroutines ---
        void tickCoroutines(float) override {}
        void tickFixedUpdateCoroutines() override { ++fixedCoroutineTicks; }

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
        std::optional<services::ScriptInstanceInfo> loadScript(const std::string&, services::EntityHandle) override
        {
            return std::nullopt;
        }
        void unloadScript(uint64_t) override {}
        void unloadAllScripts() override
        {
            ++unloadAllCalls;
            logSequenceAtUnloadAll = util::logSequenceCounter.load();
        }
        bool isScriptLoaded(uint64_t) const override { return true; }

        // --- misc ---
        std::string callMethodWithReturn(uint64_t, const std::string&, const std::vector<std::any>&) override
        {
            return {};
        }
        bool hasMethod(uint64_t, const std::string&, size_t) const override { return false; }
        void playVFX(uint64_t) override {}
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

    private:
        void hit(uint64_t id, const char* hook)
        {
            ++calls[{id, hook}];
            if (throwing.contains({id, hook}))
                throw std::runtime_error(message);
        }
    };

    // One entity in the global registry with one loaded, started, enabled script ("test://<name>"), destroyed again at
    // the end of the test.
    class ScriptedEntity
    {
    public:
        ScriptedEntity(const std::string& name, uint64_t instanceId)
            : path("test://" + name)
            , entity(name) // adds NameComponent(isActive=true) + UUID + Transform
        {
            auto& scripts = entity.addComponent<components::ScriptComponent>();
            components::ScriptEntry script;
            script.scriptPath = path;
            script.enabled = true;
            script.started = true;
            script.instanceId = instanceId;
            scripts.scripts.push_back(script);
        }

        ~ScriptedEntity()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.valid(entity.getHandle()))
                registry.destroy(entity.getHandle());
        }

        ScriptedEntity(const ScriptedEntity&) = delete;
        ScriptedEntity& operator=(const ScriptedEntity&) = delete;

        components::ScriptEntry& script()
        {
            return scene::EntityRegistry::getRegistry()
                .get<components::ScriptComponent>(entity.getHandle())
                .scripts.front();
        }

        services::EntityHandle handle() const { return services::internal::toHandle(entity.getHandle()); }

        const std::string path;

    private:
        scene::Entity entity;
    };

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path file = *root / relative;
        REQUIRE_MESSAGE(fs::exists(file), "missing " << file.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(file));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("ScriptHookErrors")
{
    TEST_CASE("script hook errors: the reporter logs a first error once, then counts at powers of ten and on flush")
    {
        using services::ScriptHook;
        services::ScriptErrorReporter reporter;
        const uint64_t id = 1835001;
        const std::string path = "test://HookErrorsReporter";
        const std::string entity = "HookErrorsReporterEntity";
        const std::string onEntity = "on '" + entity + "'";
        LogWatch watch;

        reporter.report(id, ScriptHook::Update, path, entity, "boom");
        CHECK(watch.count({path}) == 1);
        CHECK(watch.count({path, onEntity, "threw in onUpdate: boom"}) == 1);

        // The 2nd to 9th identical reports log nothing; the 10th logs the count.
        for (int i = 2; i <= 9; ++i)
            reporter.report(id, ScriptHook::Update, path, entity, "boom");
        CHECK(watch.count({path}) == 1);
        reporter.report(id, ScriptHook::Update, path, entity, "boom");
        CHECK(watch.count({path}) == 2);
        CHECK(watch.count({path, onEntity, "threw in onUpdate 10 times: boom"}) == 1);

        // Three more, then a different message: the three uncounted repeats are logged first, then the new error.
        for (int i = 0; i < 3; ++i)
            reporter.report(id, ScriptHook::Update, path, entity, "boom");
        CHECK(watch.count({path}) == 2);
        reporter.report(id, ScriptHook::Update, path, entity, "bang");
        CHECK(watch.count({path}) == 4);
        CHECK(watch.count({path, onEntity, "threw in onUpdate: repeated 3 more times: boom"}) == 1);
        CHECK(watch.count({path, onEntity, "threw in onUpdate: bang"}) == 1);
        const auto summary = watch.firstSequence({path, "repeated 3 more times: boom"});
        const auto newError = watch.firstSequence({path, "threw in onUpdate: bang"});
        REQUIRE(summary.has_value());
        REQUIRE(newError.has_value());
        CHECK(*summary < *newError);

        // Another hook of the same instance is an error of its own.
        reporter.report(id, ScriptHook::LateUpdate, path, entity, "bang");
        CHECK(watch.count({path, onEntity, "threw in onLateUpdate: bang"}) == 1);
        CHECK(watch.count({path}) == 5);

        // flush logs the uncounted repeats once (onLateUpdate has none); a second flush logs nothing.
        for (int i = 0; i < 4; ++i)
            reporter.report(id, ScriptHook::Update, path, entity, "bang");
        CHECK(watch.count({path}) == 5);
        reporter.flush();
        CHECK(watch.count({path, onEntity, "threw in onUpdate: repeated 4 more times: bang"}) == 1);
        CHECK(watch.count({path}) == 6);
        reporter.flush();
        CHECK(watch.count({path}) == 6);

        // After a flush the same error is a first error again.
        reporter.report(id, ScriptHook::Update, path, entity, "bang");
        CHECK(watch.count({path, onEntity, "threw in onUpdate: bang"}) == 2);
        CHECK(watch.count({path}) == 7);
    }

    TEST_CASE("script hook errors: forget logs one instance's uncounted repeats and lets its id start fresh")
    {
        using services::ScriptHook;
        services::ScriptErrorReporter reporter;
        const uint64_t idA = 1835011;
        const uint64_t idB = 1835012;
        const std::string pathA = "test://HookErrorsForgotten";
        const std::string pathB = "test://HookErrorsKept";
        LogWatch watch;

        for (int i = 0; i < 2; ++i)
        {
            reporter.report(idA, ScriptHook::FixedUpdate, pathA, "Forgotten", "boom");
            reporter.report(idB, ScriptHook::FixedUpdate, pathB, "Kept", "boom");
        }
        CHECK(watch.count({pathA}) == 1);
        CHECK(watch.count({pathB}) == 1);

        reporter.forget(idA);
        CHECK(watch.count({pathA, "threw in onFixedUpdate: repeated 1 more time: boom"}) == 1);
        CHECK(watch.count({pathA}) == 2);
        CHECK(watch.count({pathB}) == 1); // the other instance keeps its entry

        reporter.report(idA, ScriptHook::FixedUpdate, pathA, "Forgotten", "boom");
        CHECK(watch.count({pathA, "threw in onFixedUpdate: boom"}) == 2); // a first error again
        CHECK(watch.count({pathA}) == 3);

        reporter.flush();
        CHECK(watch.count({pathB, "threw in onFixedUpdate: repeated 1 more time: boom"}) == 1);
        CHECK(watch.count({pathA}) == 3); // its new entry had no repeats
    }

    TEST_CASE("script hook errors: fixedUpdateScripts reports a throwing onFixedUpdate once and keeps calling scripts")
    {
        ThrowingScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t badId = 1835101;
        const uint64_t goodId = 1835102;
        ScriptedEntity bad("HookErrorsFixedThrower", badId);
        ScriptedEntity good("HookErrorsFixedWorker", goodId);
        provider.throwIn(badId, "onFixedUpdate");
        LogWatch watch;

        for (int i = 0; i < 10; ++i)
        {
            CHECK_NOTHROW(service.fixedUpdateScripts(0.02f));
        }

        // One error line, and at the 10th step one count line; never one line per step.
        CHECK(watch.count({bad.path, "on 'HookErrorsFixedThrower'", "threw in onFixedUpdate: boom"}) == 1);
        CHECK(watch.count({bad.path, "on 'HookErrorsFixedThrower'", "threw in onFixedUpdate 10 times: boom"}) == 1);
        CHECK(watch.count({bad.path}) == 2);
        CHECK(watch.count({good.path}) == 0);

        CHECK(provider.count(badId, "onFixedUpdate") == 10);
        CHECK(provider.count(goodId, "onFixedUpdate") == 10);
        CHECK(provider.fixedCoroutineTicks == 10);
    }

    TEST_CASE("script hook errors: updateScripts and lateUpdateScripts report a throwing onUpdate and onLateUpdate")
    {
        ThrowingScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        // started + instanceId != 0: updateScripts skips the load and start blocks and goes straight to onUpdate
        // (its ClearConsumedActionsCommand is try/catch-guarded when no handler is registered).
        const uint64_t updateId = 1835201;
        const uint64_t lateId = 1835202;
        ScriptedEntity updater("HookErrorsUpdateThrower", updateId);
        ScriptedEntity later("HookErrorsLateThrower", lateId);
        provider.throwIn(updateId, "onUpdate");
        provider.throwIn(lateId, "onLateUpdate");
        LogWatch watch;

        for (int i = 0; i < 3; ++i)
        {
            CHECK_NOTHROW(service.updateScripts(0.016f));
            CHECK_NOTHROW(service.lateUpdateScripts(0.016f));
        }

        CHECK(watch.count({updater.path, "on 'HookErrorsUpdateThrower'", "threw in onUpdate: boom"}) == 1);
        CHECK(watch.count({updater.path}) == 1);
        CHECK(watch.count({later.path, "on 'HookErrorsLateThrower'", "threw in onLateUpdate: boom"}) == 1);
        CHECK(watch.count({later.path}) == 1);

        // Every hook still ran every frame, the throwing ones included.
        CHECK(provider.count(updateId, "onUpdate") == 3);
        CHECK(provider.count(updateId, "onLateUpdate") == 3);
        CHECK(provider.count(lateId, "onUpdate") == 3);
        CHECK(provider.count(lateId, "onLateUpdate") == 3);
    }

    TEST_CASE("script hook errors: stopAllScripts destroys a script whose onDisable throws and logs the repeats first")
    {
        ThrowingScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t id = 1835301;
        ScriptedEntity stopper("HookErrorsStopThrower", id);
        provider.throwIn(id, "onFixedUpdate");
        provider.throwIn(id, "onDisable");
        LogWatch watch;

        for (int i = 0; i < 3; ++i)
            service.fixedUpdateScripts(0.02f);
        CHECK(watch.count({stopper.path}) == 1);

        CHECK_NOTHROW(service.stopAllScripts());

        // The throw no longer skips onDestroy and the reset.
        CHECK(provider.count(id, "onDisable") == 1);
        CHECK(provider.count(id, "onDestroy") == 1);
        CHECK(provider.unloadAllCalls == 1);
        const components::ScriptEntry& script = stopper.script();
        CHECK(script.instanceId == 0);
        CHECK_FALSE(script.started);
        CHECK(script.playbackState == services::ScriptPlaybackState::Stopped);

        CHECK(watch.count({stopper.path, "on 'HookErrorsStopThrower'", "threw in onDisable: boom"}) == 1);
        CHECK(watch.count({stopper.path, "threw in onFixedUpdate: repeated 2 more times: boom"}) == 1);
        CHECK(watch.count({stopper.path}) == 3);

        // The repeats went out before the provider unloaded the scripts: instance ids start again at 1 after that.
        const auto summary = watch.firstSequence({stopper.path, "repeated 2 more times"});
        REQUIRE(summary.has_value());
        CHECK(*summary < provider.logSequenceAtUnloadAll);
    }

    TEST_CASE("script hook errors: destroying a scripted entity logs its uncounted repeats at once")
    {
        ThrowingScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t id = 1835501;
        auto doomed = std::make_unique<ScriptedEntity>("HookErrorsDestroyed", id);
        const std::string path = doomed->path;
        provider.throwIn(id, "onFixedUpdate");
        LogWatch watch;

        for (int i = 0; i < 3; ++i)
            service.fixedUpdateScripts(0.02f);
        CHECK(watch.count({path}) == 1);

        // A scene clear, a sector unload or a script destroying its entity, not detachScript: the ScriptComponent's
        // on_destroy forgets the instance, so its repeats are logged now and not only at Stop.
        doomed.reset();
        CHECK(watch.count({path, "on 'HookErrorsDestroyed'", "threw in onFixedUpdate: repeated 2 more times: boom"}) == 1);
        CHECK(watch.count({path}) == 2);

        // Nothing is left for Stop to log.
        service.stopAllScripts();
        CHECK(watch.count({path}) == 2);
    }

    TEST_CASE("script hook errors: setScriptEnabled reports a throwing onDisable and onEnable")
    {
        ThrowingScriptingProvider provider;
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScriptingServiceImpl service(&provider, sceneGraph);

        const uint64_t id = 1835401;
        ScriptedEntity toggled("HookErrorsToggleThrower", id);
        toggled.script().playbackState = services::ScriptPlaybackState::Playing;
        provider.throwIn(id, "onEnable");
        provider.throwIn(id, "onDisable");
        LogWatch watch;

        CHECK_NOTHROW(service.setScriptEnabled(toggled.handle(), toggled.path, false));
        CHECK_FALSE(toggled.script().enabled);
        CHECK(provider.count(id, "onDisable") == 1);
        CHECK(watch.count({toggled.path, "on 'HookErrorsToggleThrower'", "threw in onDisable: boom"}) == 1);

        CHECK_NOTHROW(service.setScriptEnabled(toggled.handle(), toggled.path, true));
        CHECK(toggled.script().enabled);
        CHECK(provider.count(id, "onEnable") == 1);
        CHECK(watch.count({toggled.path, "on 'HookErrorsToggleThrower'", "threw in onEnable: boom"}) == 1);
        CHECK(watch.count({toggled.path}) == 2);
    }

    TEST_CASE("script hook errors: the adapter rethrows the five hooks and the Runtime guards its fixed-update callback")
    {
        const std::string adapter = compactSource("VFEngine/core/adapters/scripting/ScriptingAdapterLifecycle.cpp");
        CHECK(adapter.find("catch(conststd::exception&){}") == std::string::npos);
        // onUpdate, onFixedUpdate, onLateUpdate, onEnable and onDisable rethrow; onStart and onDestroy log and return.
        CHECK(countOccurrences(adapter, "throw;") == 5);

        // A script task of a behavior tree says "running" or "success" with a literal, which mType keeps as an
        // interned string: value::isString is false for it, and the tree took every task as failed.
        CHECK(adapter.find("if(value::isAnyString(result))") != std::string::npos);
        const std::string trees = compactSource("VFEngine/core/adapters/ai/BehaviorTreeAdapter.cpp");
        CHECK(trees.find("hasMethod(instanceId,\"onEnd\",1)") != std::string::npos); // onEnd(bool success)
        CHECK(trees.find("hasMethod(sit->second,\"onAbort\",0)") != std::string::npos);

        // The four optional hooks (Behaviour declares none of them) are skipped when the class does not declare them,
        // so a script without onLateUpdate does not report "Method 'onLateUpdate' not found" every frame (the live
        // check of VK-1835 logged 176 such lines in 30 s of RTSDemo). onUpdate, onStart and onDestroy stay required.
        CHECK(adapter.find("\"onFixedUpdate\",{value::Value(fixedDeltaTime)},HookKind::Optional);") != std::string::npos);
        CHECK(adapter.find("\"onLateUpdate\",{value::Value(static_cast<double>(deltaTime))},HookKind::Optional);")
              != std::string::npos);
        CHECK(adapter.find("\"onEnable\",{},HookKind::Optional);") != std::string::npos);
        CHECK(adapter.find("\"onDisable\",{},HookKind::Optional);") != std::string::npos);
        CHECK(countOccurrences(adapter, "HookKind::Optional);") == 4);
        CHECK(adapter.find("\"onUpdate\",{value::Value(static_cast<double>(deltaTime))});") != std::string::npos);
        CHECK(adapter.find("\"onStart\",{});") != std::string::npos);
        CHECK(adapter.find("\"onDestroy\",{});") != std::string::npos);
        CHECK(adapter.find("if(kind==HookKind::Optional&&!declaresInstanceMethod(instance,methodName,args.size()))return;")
              != std::string::npos);
        CHECK(adapter.find("returnclassDef&&classDef->findInstanceMethodInHierarchy(methodName,argCount)!=nullptr;")
              != std::string::npos);
        // The skip uses the lookup mType's VM makes before it throws MethodNotFoundException: name + explicit argument
        // count. If the VM's lookup changes, the adapter's must change with it.
        const std::string vm = compactSource("dependencies/mType/mType/vm/runtime/VirtualMachineInteropCall.cpp");
        CHECK(vm.find("size_targCount=args.size();automethod=classDef->findInstanceMethodInHierarchy(methodName,argCount);"
                      "if(!method){throwerrors::MethodNotFoundException(")
              != std::string::npos);

        const std::string runtime = compactSource("VFEngine/runtime/handlers/RuntimeHandler.cpp");
        CHECK(runtime.find("try{scriptingService->fixedUpdateScripts(fixedDt);}") != std::string::npos);

        // The service logs the uncounted repeats before the unload restarts the instance ids, and forgets a detached
        // script's errors before its id is unloaded.
        const std::string service = compactSource("VFEngine/services/impl/scripting/ScriptingServiceImpl.cpp");
        CHECK(service.find("errorReporter.flush();scriptingProvider->unloadAllScripts();") != std::string::npos);
        CHECK(service.find("errorReporter.forget(instanceId);scriptingProvider->unloadScript(instanceId);")
              != std::string::npos);
    }
}
