#include "print/Log.hpp"
#include "crash/CrashHandler.hpp"
#include "ScriptingServiceImpl.hpp"
#include "../../events/scripting/ScriptingEvents.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "../../events/scene/SceneSettingsEvents.hpp"
#include "../../events/input/ActionMappingEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include <asset/AssetRef.hpp>
#include <cassert>
#include <exception>
#include <filesystem>
#include <algorithm>
#include <utility>

namespace services
{
    using internal::fromHandle;
    using internal::toHandle;

    namespace
    {
        // Null when a callback has ended this script meanwhile.
        components::ScriptEntry* findInstance(entt::registry& registry, entt::entity entity, uint64_t instanceId)
        {
            if (!registry.valid(entity)) return nullptr;
            auto* scriptComp = registry.try_get<components::ScriptComponent>(entity);
            if (!scriptComp) return nullptr;

            const auto it = std::ranges::find(scriptComp->scripts, instanceId, &components::ScriptEntry::instanceId);
            return it == scriptComp->scripts.end() ? nullptr : &*it;
        }

        // The entry that is still to get its instance; null when it is gone or another one by now.
        components::ScriptEntry* findWaitingEntry(entt::registry& registry, entt::entity entity, size_t scriptIndex,
                                                  const std::string& scriptPath)
        {
            if (!registry.valid(entity)) return nullptr;
            auto* scriptComp = registry.try_get<components::ScriptComponent>(entity);
            if (!scriptComp || scriptIndex >= scriptComp->scripts.size()) return nullptr;

            components::ScriptEntry& entry = scriptComp->scripts[scriptIndex];
            return entry.instanceId == 0 && entry.scriptPath == scriptPath ? &entry : nullptr;
        }
    }

    ScriptingServiceImpl::ScriptingServiceImpl(IScriptingProvider* scriptingProvider,
                                               std::shared_ptr<scene::SceneGraphSystem> sceneGraph)
        : scriptingProvider(scriptingProvider)
          , sceneGraph(sceneGraph)
    {
        assert(scriptingProvider && "ScriptingProvider must not be null");
        assert(sceneGraph && "SceneGraphSystem must not be null");

        // Catch every mutation path that adds/removes ScriptComponents
        // (scene load/clear, entity destruction, runtime spawns) so the cached
        // update list rebuilds on demand
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.on_construct<components::ScriptComponent>().connect<&ScriptingServiceImpl::onScriptComponentChanged>(this);
        registry.on_destroy<components::ScriptComponent>().connect<&ScriptingServiceImpl::onScriptComponentDestroyed>(this);
    }

    ScriptingServiceImpl::~ScriptingServiceImpl()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.on_construct<components::ScriptComponent>().disconnect<&ScriptingServiceImpl::onScriptComponentChanged>(this);
        registry.on_destroy<components::ScriptComponent>().disconnect<&ScriptingServiceImpl::onScriptComponentDestroyed>(this);
    }

    void ScriptingServiceImpl::onScriptComponentChanged(entt::registry&, entt::entity)
    {
        scriptListDirty = true;
    }

    void ScriptingServiceImpl::onScriptComponentDestroyed(entt::registry& registry, entt::entity entity)
    {
        scriptListDirty = true;

        // VK-1835: an instance whose entity goes away another way than detachScript (a scene clear, a sector unload,
        // a script destroying it) logs its uncounted error repeats now instead of at Stop, and its entries go.
        // on_destroy runs while the component still exists.
        for (const auto& entry : registry.get<components::ScriptComponent>(entity).scripts)
        {
            if (entry.instanceId != 0)
            {
                errorReporter.forget(entry.instanceId);
                orphanedInstances.push_back(entry.instanceId);
            }
        }
    }

    void ScriptingServiceImpl::unloadOrphanedInstances()
    {
        if (orphanedInstances.empty()) return;

        // Only the scripts of the old scene can hear its onSceneUnloaded and the onSceneLoaded of the next one: the
        // scripts of the new scene have no instance yet. So they stay until the load is over.
        try
        {
            if (::events::EventDispatcher::instance().query(events::scene::IsSceneLoadPendingQuery{})) return;
        }
        catch (const std::exception&) {} // no scene service: nothing is loading

        for (const uint64_t instanceId : orphanedInstances)
        {
            scriptingProvider->unloadScript(instanceId);
        }
        orphanedInstances.clear();
    }

    template<std::invocable Call>
    void ScriptingServiceImpl::invokeScriptHook(ScriptHook hook, uint64_t instanceId, std::string_view scriptPath,
                                                std::string_view entityName, Call&& call)
    {
        // Breadcrumb so that an *uncatchable* native fault (e.g. an mType JIT
        // access violation) inside this hook is still attributed by name in
        // the crash report written by util::installCrashHandler().
        // VK-1536: built into a reused member instead of concatenating fresh temporaries —
        // setCrashLogContext only memcpys into a fixed buffer, so the allocations this used to
        // do were the entire cost of a diagnostic that is read only if the process faults.
        crashContextScratch.clear();
        crashContextScratch += "script ";
        crashContextScratch += scriptHookName(hook);
        crashContextScratch += ": ";
        crashContextScratch += scriptPath;
        crashContextScratch += " @ '";
        crashContextScratch += entityName;
        crashContextScratch += "'";
        util::setCrashLogContext(crashContextScratch);
        try
        {
            std::forward<Call>(call)();
        }
        catch (const std::exception& e)
        {
            // Catches only mType *interpreter* errors (surfaced as C++
            // exceptions). mType *JIT* faults are SEH access violations that
            // bypass this catch entirely — those are captured by the crash
            // handler, or avoided by running with JIT off (the editor "Debug"
            // script button forces the VM into interpreter mode).
            // VK-1835: reported once per instance and hook, then only as repeat counts, instead of one line per
            // frame (or, for every hook but onUpdate, nothing at all).
            errorReporter.report(instanceId, hook, scriptPath, entityName, e.what());
        }
    }

    void ScriptingServiceImpl::collectStartedScripts(entt::registry& registry, std::vector<StartedScript>& scripts)
    {
        scripts.clear();
        for (const auto [entity, scriptComp] : registry.view<components::ScriptComponent>().each())
        {
            for (const auto& entry : scriptComp.scripts)
            {
                if (entry.started && entry.instanceId != 0) scripts.push_back({entity, entry.instanceId});
            }
        }
    }

    template<std::invocable<uint64_t> Call>
    void ScriptingServiceImpl::forEachStartedScript(ScriptHook hook, Call&& call)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        collectStartedScripts(registry, startedScratch);

        for (const StartedScript& script : startedScratch)
        {
            const auto* entry = findInstance(registry, script.entity, script.instanceId);
            if (!entry || !entry->enabled || !scene::isActiveInScene(registry, script.entity)) continue;

            // VK-1835: copied for the error report and the breadcrumb, as in updateScripts.
            entityNameScratch.clear();
            if (const auto* nameComp = registry.try_get<components::NameComponent>(script.entity))
            {
                entityNameScratch.assign(nameComp->name);
            }
            scriptPathScratch.assign(entry->scriptPath);
            invokeScriptHook(hook, script.instanceId, scriptPathScratch, entityNameScratch,
                             [&call, instanceId = script.instanceId]() { call(instanceId); });
        }
    }

    void ScriptingServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        // === Commands ===
        dispatcher.registerCommandHandler<events::scripting::AttachScriptCommand>(
            [this](const auto& cmd)
            {
                return attachScript(cmd.entity, cmd.data);
            });

        dispatcher.registerCommandHandler<events::scripting::DetachScriptCommand>(
            [this](const auto& cmd)
            {
                detachScript(cmd.entity, cmd.scriptPath);
                return true;
            });

        dispatcher.registerCommandHandler<events::scripting::SetScriptEnabledCommand>(
            [this](const auto& cmd)
            {
                setScriptEnabled(cmd.entity, cmd.scriptPath, cmd.enabled);
            });

        // === Queries ===
        dispatcher.registerQueryHandler<events::scripting::IsScriptEnabledQuery>(
            [this](const auto& query)
            {
                return isScriptEnabled(query.entity, query.scriptPath);
            });

        dispatcher.registerQueryHandler<events::scripting::GetScriptPathsQuery>(
            [this](const auto& query)
            {
                return getScriptPaths(query.entity);
            });

        dispatcher.registerQueryHandler<events::scripting::GetScriptDataQuery>(
            [this](const auto& query) -> std::optional<ScriptData>
            {
                auto enttEntity = internal::fromHandle(query.entity);
                auto& registry = scene::EntityRegistry::getRegistry();
                if (!registry.all_of<components::ScriptComponent>(enttEntity))
                {
                    return std::nullopt;
                }
                // Return first script's data, or empty data if no scripts
                const auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);
                ScriptData data;
                if (!scriptComp.scripts.empty())
                {
                    data.scriptPath = scriptComp.scripts[0].scriptRef.resolve();
                    data.enabled = scriptComp.scripts[0].enabled;
                }
                return data;
            });

        // === Build Commands ===
        dispatcher.registerCommandHandler<events::scripting::BuildScriptsCommand>(
            [this](const auto& cmd)
            {
                return buildScripts();
            });

        dispatcher.registerCommandHandler<events::scripting::CleanScriptsCommand>(
            [this](const auto& cmd)
            {
                cleanScripts();
                return true;
            });

        dispatcher.registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [this](const auto& query)
            {
                return isCompiled();
            });

        // === Debugger (VK-1371) ===
        dispatcher.registerCommandHandler<events::scripting::StartScriptDebuggerCommand>(
            [this](const events::scripting::StartScriptDebuggerCommand& cmd)
            {
                if (scriptingProvider)
                {
                    scriptingProvider->startDebugServer(cmd.port);
                }
            });

        dispatcher.registerCommandHandler<events::scripting::StopScriptDebuggerCommand>(
            [this](const events::scripting::StopScriptDebuggerCommand&)
            {
                if (scriptingProvider)
                {
                    scriptingProvider->stopDebugServer();
                }
            });

        dispatcher.registerQueryHandler<events::scripting::IsScriptDebuggerActiveQuery>(
            [this](const events::scripting::IsScriptDebuggerActiveQuery&)
            {
                return scriptingProvider && scriptingProvider->isDebuggerActive();
            });

        // === Plugin Native Function Registration ===
        dispatcher.registerCommandHandler<events::scripting::RegisterNativeScriptFunctionCommand>(
            [this](const events::scripting::RegisterNativeScriptFunctionCommand& cmd)
            {
                if (scriptingProvider)
                {
                    scriptingProvider->registerPluginNativeFunction(cmd.functionName, cmd.function);
                }
            });

        dispatcher.registerCommandHandler<events::scripting::UnregisterNativeScriptFunctionCommand>(
            [this](const events::scripting::UnregisterNativeScriptFunctionCommand& cmd)
            {
                if (scriptingProvider)
                {
                    scriptingProvider->unregisterPluginNativeFunction(cmd.functionName);
                }
            });

        // === Instance Priority ===
        dispatcher.registerCommandHandler<events::scripting::SetInstancePriorityCommand>(
            [this](const events::scripting::SetInstancePriorityCommand& cmd)
            {
                if (scriptingProvider)
                {
                    scriptingProvider->setInstancePriority(cmd.instanceId, cmd.priority);
                }
                scriptListDirty = true;  // priority drives the cached update order
            });

        // === Mode Change Subscription ===
        dispatcher.subscribe<events::editor::EditorModeChangedNotification>(
            [this](const events::editor::EditorModeChangedNotification& notification)
            {
                // Stop all scripts when exiting play mode
                if (notification.previousMode == EditorMode::Play &&
                    notification.currentMode == EditorMode::Edit)
                {
                    stopAllScripts();
                }
            });
    }

    // === Build Methods ===
    std::string ScriptingServiceImpl::getManifestPath() const
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto projectOpt = dispatcher.query(events::project::GetCurrentProjectQuery{});

        if (projectOpt.has_value())
        {
            std::filesystem::path workingDir(projectOpt->workingDirectory);
            return (workingDir / "scripts" / "scripts.mtproj").string();
        }

        vfLogWarning("[Script] No project loaded, cannot determine manifest path");
        return "";
    }

    ScriptBuildResult ScriptingServiceImpl::buildScripts()
    {
        vfLogInfo("[Script] Building scripts...");

        std::string manifestPath = getManifestPath();
        if (manifestPath.empty())
        {
            ScriptBuildResult result;
            result.success = false;
            result.errors.push_back("No project loaded");
            return result;
        }

        auto result = scriptingProvider->buildScripts(manifestPath);

        // Load the compiled scripts if build was successful
        if (result.success)
        {
            scriptingProvider->loadCompiledScripts(manifestPath);
        }

        return result;
    }

    void ScriptingServiceImpl::cleanScripts()
    {
        vfLogInfo("[Script] Cleaning scripts...");
        std::string manifestPath = getManifestPath();
        if (!manifestPath.empty())
        {
            scriptingProvider->cleanScripts(manifestPath);
        }
    }

    bool ScriptingServiceImpl::isCompiled() const
    {
        return scriptingProvider->isCompiled();
    }

    bool ScriptingServiceImpl::attachScript(EntityHandle entity, const ScriptData& data)
    {
        auto enttEntity = fromHandle(entity);
        auto& registry = scene::EntityRegistry::getRegistry();

        // Add ScriptComponent if not present
        if (!registry.all_of<components::ScriptComponent>(enttEntity))
        {
            registry.emplace<components::ScriptComponent>(enttEntity);
        }

        // If no script path provided, just ensure component exists (for "Add Component" UI flow)
        if (data.scriptPath.empty())
        {
            vfLogInfo("[Script] Added empty ScriptComponent to entity");
            return true;
        }

        auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);

        // Check if script already attached
        if (scriptComp.hasScriptPath(data.scriptPath))
        {
            vfLogWarning("[Script] Script '{}' already attached to entity", data.scriptPath);
            return false;
        }

        auto scriptRef = asset::AssetRef::fromPath(data.scriptPath);

        // Just store the script ref - actual loading happens when Play is pressed
        components::ScriptEntry entry;
        entry.scriptRef = scriptRef;
        entry.scriptPath = data.scriptPath;
        entry.enabled = data.enabled;
        // Carry the full authored set: this is the only path an entity duplicate has to
        // reconstruct its scripts (ComponentClone excludes ScriptComponent), so anything not
        // copied here is silently lost on duplicate.
        entry.inputPriority = data.inputPriority;
        entry.updateInterval = data.updateInterval;
        entry.tickSignificance = data.tickSignificance;
        entry.pinFullRate = data.pinFullRate;

        scriptComp.scripts.push_back(entry);
        scriptListDirty = true;

        vfLogInfo("[Script] Attached script '{}' to entity (total scripts: {})",
                  data.scriptPath, scriptComp.scripts.size());
        return true;
    }

    void ScriptingServiceImpl::detachScript(EntityHandle entity, const std::string& scriptPath)
    {
        auto enttEntity = fromHandle(entity);
        auto& registry = scene::EntityRegistry::getRegistry();

        if (!registry.valid(enttEntity) || !registry.all_of<components::ScriptComponent>(enttEntity))
        {
            return;
        }

        auto* entry = registry.get<components::ScriptComponent>(enttEntity).findByPath(scriptPath);

        if (!entry)
        {
            return;
        }

        const uint64_t instanceId = entry->instanceId;

        // Call onDestroy if script was started
        if (entry->started)
        {
            // First, or an onDestroy that destroys its own entity would come back here without end.
            entry->started = false;
            scriptingProvider->callOnDestroy(instanceId);
            if (!findInstance(registry, enttEntity, instanceId)) return; // it did, and this script is detached
        }

        // VK-1835: log this instance's uncounted error repeats now and forget its errors.
        errorReporter.forget(instanceId);

        // Unload from provider
        scriptingProvider->unloadScript(instanceId);

        // Remove from component (shifts the remaining entries' indices)
        auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);
        scriptComp.removeByPath(scriptPath);
        scriptListDirty = true;

        // Remove component entirely if no scripts left
        if (scriptComp.scripts.empty())
        {
            registry.remove<components::ScriptComponent>(enttEntity);
        }

        vfLogInfo("[Script] Detached script '{}' from entity", scriptPath);
    }

    std::vector<std::string> ScriptingServiceImpl::getScriptPaths(EntityHandle entity) const
    {
        auto enttEntity = fromHandle(entity);
        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<std::string> paths;

        if (!registry.all_of<components::ScriptComponent>(enttEntity))
        {
            return paths;
        }

        const auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);
        for (const auto& entry : scriptComp.scripts)
        {
            if (!entry.scriptPath.empty())
            {
                paths.push_back(entry.scriptPath);
            }
            else
            {
                paths.push_back(entry.scriptRef.resolve());
            }
        }
        return paths;
    }

    void ScriptingServiceImpl::setScriptEnabled(EntityHandle entity, const std::string& scriptPath, bool enabled)
    {
        auto enttEntity = fromHandle(entity);
        auto& registry = scene::EntityRegistry::getRegistry();

        if (!registry.all_of<components::ScriptComponent>(enttEntity))
        {
            return;
        }

        auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);
        auto* entry = scriptComp.findByPath(scriptPath);
        if (entry)
        {
            bool wasEnabled = entry->enabled;
            entry->enabled = enabled;

            if (entry->started && entry->playbackState == ScriptPlaybackState::Playing && wasEnabled != enabled)
            {
                // VK-1835: copies for the error report, since the hook may destroy its own entity.
                std::string entityName;
                if (const auto* nameComp = registry.try_get<components::NameComponent>(enttEntity))
                {
                    entityName = nameComp->name;
                }
                const std::string path = entry->scriptPath;
                const uint64_t instanceId = entry->instanceId;

                // Not invokeScriptHook: a script may toggle another script from inside its own hook, and
                // re-pointing (then clearing) the crash breadcrumb here would leave that outer hook unattributed.
                const ScriptHook hook = enabled ? ScriptHook::Enable : ScriptHook::Disable;
                try
                {
                    if (enabled)
                    {
                        scriptingProvider->callOnEnable(instanceId);
                    }
                    else
                    {
                        scriptingProvider->callOnDisable(instanceId);
                    }
                }
                catch (const std::exception& e)
                {
                    errorReporter.report(instanceId, hook, path, entityName, e.what());
                }
            }
        }
    }

    bool ScriptingServiceImpl::isScriptEnabled(EntityHandle entity, const std::string& scriptPath) const
    {
        auto enttEntity = fromHandle(entity);
        auto& registry = scene::EntityRegistry::getRegistry();

        if (!registry.all_of<components::ScriptComponent>(enttEntity))
        {
            return false;
        }

        const auto& scriptComp = registry.get<components::ScriptComponent>(enttEntity);
        const auto* entry = scriptComp.findByPath(scriptPath);
        return entry ? entry->enabled : false;
    }

    void ScriptingServiceImpl::rebuildScriptUpdateList(entt::registry& registry)
    {
        cachedUpdateList.clear();

        auto view = registry.view<components::ScriptComponent>();
        for (auto entity : view)
        {
            auto& scriptComp = view.get<components::ScriptComponent>(entity);
            for (size_t i = 0; i < scriptComp.scripts.size(); ++i)
            {
                cachedUpdateList.push_back({entity, i, scriptComp.scripts[i].inputPriority});
            }
        }

        // Sort by priority descending (higher priority scripts execute first)
        std::stable_sort(cachedUpdateList.begin(), cachedUpdateList.end(),
            [](const ScriptUpdateEntry& a, const ScriptUpdateEntry& b)
            {
                return a.priority > b.priority;
            });

        scriptListDirty = false;
    }

    void ScriptingServiceImpl::updateScripts(float deltaTime)
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        // Clear per-frame action consumption (guard against handler being unregistered during shutdown)
        try { dispatcher.execute(events::input::ClearConsumedActionsCommand{}); }
        catch (...) {}

        unloadOrphanedInstances();

        auto& registry = scene::EntityRegistry::getRegistry();

        if (scriptListDirty)
        {
            rebuildScriptUpdateList(registry);
        }

        for (const auto& [entity, scriptIndex, priority] : cachedUpdateList)
        {
            // Entities/scripts can be destroyed mid-frame by other scripts —
            // validate the cached entry and queue a rebuild if it went stale
            if (!registry.valid(entity) || !registry.all_of<components::ScriptComponent>(entity))
            {
                scriptListDirty = true;
                continue;
            }

            if (!scene::isActiveInScene(registry, entity)) continue;

            // VK-1536: assign() into a reused member rather than a fresh local — this runs for every
            // script every frame, and the copy is deliberate (see invokeScriptHook).
            entityNameScratch.clear();
            if (const auto* nameComp = registry.try_get<components::NameComponent>(entity))
            {
                entityNameScratch.assign(nameComp->name);
            }

            auto& scriptComp = registry.get<components::ScriptComponent>(entity);
            if (scriptIndex >= scriptComp.scripts.size())
            {
                scriptListDirty = true;
                continue;
            }

            auto& entry = scriptComp.scripts[scriptIndex];
            if (!entry.enabled) continue;

            // Load script if needed
            if (entry.instanceId == 0 && (!entry.scriptPath.empty() || entry.scriptRef.isValid()))
            {
                // Prefer resolved asset ref (absolute path) over stored scriptPath (may be relative)
                std::string path;
                if (entry.scriptRef.isValid())
                {
                    std::string resolved = entry.scriptRef.resolve();
                    if (!resolved.empty())
                        path = resolved;
                }
                if (path.empty())
                    path = entry.scriptPath;

                // Resolve relative paths against project working directory
                if (!path.empty() && !std::filesystem::path(path).is_absolute())
                {
                    auto& disp = ::events::EventDispatcher::instance();
                    auto projectOpt = disp.query(events::project::GetCurrentProjectQuery{});
                    if (projectOpt.has_value())
                    {
                        auto absPath = std::filesystem::path(projectOpt->workingDirectory) / path;
                        if (std::filesystem::exists(absPath))
                            path = absPath.string();
                    }
                }

                const std::string waitingPath = entry.scriptPath;
                auto info = scriptingProvider->loadScript(path, toHandle(entity));
                if (info.has_value())
                {
                    // The constructor ran: it may have destroyed this entity, or attached and detached scripts of it.
                    components::ScriptEntry* loaded = findWaitingEntry(registry, entity, scriptIndex, waitingPath);
                    if (!loaded)
                    {
                        scriptingProvider->unloadScript(info->instanceId);
                        continue;
                    }

                    loaded->instanceId = info->instanceId;
                    loaded->playbackState = ScriptPlaybackState::Playing;
                    scriptingProvider->setInstancePriority(info->instanceId, loaded->inputPriority);

                    // VK-1726: a loaded save slot restores this instance's @Saveable fields here (SaveService),
                    // before playVFX runs its onStart.
                    events::scripting::ScriptInstanceCreatedNotification created;
                    created.instanceId = info->instanceId;
                    created.entity = toHandle(entity);
                    if (registry.all_of<components::UUIDComponent>(entity))
                    {
                        created.entityUUID = registry.get<components::UUIDComponent>(entity).id.getValue();
                    }
                    created.className = scriptingProvider->getInstanceClassName(info->instanceId);
                    dispatcher.publish(created);

                    // onStart may destroy this entity or detach a script of it: then `entry` is gone or another one.
                    scriptingProvider->playVFX(info->instanceId);
                    if (findInstance(registry, entity, info->instanceId) != &entry) continue;
                }
                else
                {
                    continue;
                }
            }

            if (!entry.started && entry.playbackState == ScriptPlaybackState::Stopped)
            {
                entry.playbackState = ScriptPlaybackState::Playing;
                const uint64_t instanceId = entry.instanceId;
                scriptingProvider->playVFX(instanceId);
                if (findInstance(registry, entity, instanceId) != &entry) continue;
            }

            if (entry.playbackState == ScriptPlaybackState::Playing && !entry.started)
            {
                entry.started = true;
                if (entry.enabled)
                {
                    scriptPathScratch.assign(entry.scriptPath);
                    const uint64_t instanceId = entry.instanceId;
                    invokeScriptHook(ScriptHook::Enable, instanceId, scriptPathScratch, entityNameScratch,
                                     [this, instanceId]()
                                     {
                                         scriptingProvider->callOnEnable(instanceId);
                                     });
                    if (findInstance(registry, entity, instanceId) != &entry) continue;
                }
            }

            // VK-1536 tick governor. Placed AFTER the load/start blocks above on purpose: a script
            // must still load and receive onStart/onEnable at full rate, so throttling only ever
            // affects how often onUpdate runs, never whether the script comes alive.
            const float effInterval = entry.updateInterval;

            scripting::ScriptTickInputs tickIn;
            tickIn.accumulator = entry.tickAccumulator;
            tickIn.dt = deltaTime;
            tickIn.interval = effInterval;
            tickIn.firstTickDone = entry.tickFirstDone;
            tickIn.instanceId = entry.instanceId;

            const scripting::ScriptTickDecision tick = scripting::evaluateScriptTick(tickIn);
            entry.tickAccumulator = tick.accumulator;
            entry.tickFirstDone = tick.firstTickDone;
            if (!tick.shouldTick) continue;

            // Both names are copies, not views: the script may destroy its own entity (and its
            // NameComponent and ScriptComponent) inside onUpdate.
            scriptPathScratch.assign(entry.scriptPath);
            invokeScriptHook(ScriptHook::Update, entry.instanceId, scriptPathScratch, entityNameScratch,
                             [this, instanceId = entry.instanceId, tickDt = tick.tickDt]()
                             {
                                 scriptingProvider->callOnUpdate(instanceId, tickDt);
                             });
        }

        // Re-point the breadcrumb away from the last script: a native fault in
        // tickCoroutines (a likely JIT-fault site) or in later frame work must not
        // be misattributed in the crash report to the last onUpdate that ran.
        util::setCrashLogContext("script coroutines tick");
        scriptingProvider->tickCoroutines(deltaTime);
        util::setCrashLogContext("");

        // VK-1726: every enabled script on an active entity has its instance now (a pending LoadGame finishes here).
        dispatcher.publish(events::scripting::ScriptUpdatePassCompletedNotification{});
    }

    void ScriptingServiceImpl::fixedUpdateScripts(float fixedDeltaTime)
    {
        forEachStartedScript(ScriptHook::FixedUpdate, [this, fixedDeltaTime](uint64_t instanceId)
        {
            scriptingProvider->callOnFixedUpdate(instanceId, fixedDeltaTime);
        });

        // Re-point the breadcrumb away from the last script, as updateScripts does before its coroutine tick.
        crashContextScratch.assign("script fixed-update coroutines tick");
        util::setCrashLogContext(crashContextScratch);
        scriptingProvider->tickFixedUpdateCoroutines();
        util::setCrashLogContext("");
    }

    void ScriptingServiceImpl::lateUpdateScripts(float deltaTime)
    {
        forEachStartedScript(ScriptHook::LateUpdate, [this, deltaTime](uint64_t instanceId)
        {
            scriptingProvider->callOnLateUpdate(instanceId, deltaTime);
        });

        // A native fault in later frame work must not be attributed to the last onLateUpdate that ran.
        util::setCrashLogContext("");
    }

    void ScriptingServiceImpl::stopAllScripts()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<StartedScript> scripts;
        collectStartedScripts(registry, scripts);

        // Call onDisable then onDestroy for started scripts
        for (const auto [entity, instanceId] : scripts)
        {
            auto* entry = findInstance(registry, entity, instanceId);
            if (entry && entry->started && entry->enabled)
            {
                // VK-1835: reported here, so a throwing onDisable no longer skips onDestroy and the reset.
                entityNameScratch.clear();
                if (const auto* nameComp = registry.try_get<components::NameComponent>(entity))
                {
                    entityNameScratch.assign(nameComp->name);
                }
                scriptPathScratch.assign(entry->scriptPath);
                invokeScriptHook(ScriptHook::Disable, instanceId, scriptPathScratch, entityNameScratch,
                                 [this, id = instanceId]()
                                 {
                                     scriptingProvider->callOnDisable(id);
                                 });
                entry = findInstance(registry, entity, instanceId);
            }
            if (entry && entry->started)
            {
                entry->started = false; // first, as in detachScript
                scriptingProvider->callOnDestroy(instanceId);
            }
        }

        for (auto [entity, scriptComp] : registry.view<components::ScriptComponent>().each())
        {
            for (auto& entry : scriptComp.scripts)
            {
                // Reset script entry state
                entry.instanceId = 0;
                entry.started = false;
                entry.playbackState = ScriptPlaybackState::Stopped;
            }
        }

        // The last onDisable's breadcrumb must not name a fault in the unload or later work.
        util::setCrashLogContext("");

        // VK-1835: before the unload, which starts the instance ids again at 1.
        errorReporter.flush();
        scriptingProvider->unloadAllScripts();
        orphanedInstances.clear();
        scriptListDirty = true;
        vfLogInfo("[Script] All scripts stopped");
    }
}
