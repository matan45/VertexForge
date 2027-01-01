#include "EditorHandler.hpp"
#include "editor/EditorBootstrap.hpp"
#include "impl/physics/PhysicsPlayModeHandler.hpp"
#include "impl/vfx/VFXPlayModeHandler.hpp"
#include "impl/vfx/VFXSequencePlayModeHandler.hpp"
#include "impl/vfx/VFXRuntimeServiceImpl.hpp"
#include "impl/vfx/VFXEditPreviewHandler.hpp"
#include "impl/ai/BehaviorTreePlayModeHandler.hpp"
#include "impl/render/RenderTexturePlayModeHandler.hpp"
#include "impl/threading/FrameTaskGraph.hpp"
#include "core/PluginManager.hpp"
#include "../../core/audio/AudioSceneUpdater.hpp"
#include "time/Timer.hpp"
#include "print/Log.hpp"
#include "threading/EditorTaskStats.hpp"
#include "events/EventDispatcher.hpp"
#include "events/weather/WeatherEvents.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "events/render/AtmosphereEvents.hpp"
#include "events/vfx/VFXRuntimeEvents.hpp"

#include <chrono>
#include <stdexcept>

namespace handlers
{
    namespace
    {
        // Weather and water belong to the world but also run in Edit mode: game time in Play (0 while paused), else
        // real time.
        float worldDelta(bool playing)
        {
            return static_cast<float>(playing ? engineTime::Timer::getGameDeltaTime() : engineTime::Timer::getDeltaTime());
        }
    }

    void EditorHandler::buildFrameTaskGraph()
    {
        frameTaskGraph = std::make_unique<services::FrameTaskGraph>();

        // VK-1822..1826: how this graph stays race-free. EnTT has no locking, and almost every task can create or
        // destroy entities: scripts run inside Scripts, BehaviorTrees (ScriptTask) and LateScripts, and the script
        // event bridges call mType inline from whichever task publishes (Input, Weather, PhysicsSync, Navmesh, VFX).
        // So every task states its RegistryAccess, and compile() refuses a Structural task that is unordered with any
        // other task touching the registry. In practice every Structural task sits on one chain:
        //   Input -> Weather -> PhysicsKick -> {SunSync | Ocean} -> PhysicsSync -> Scripts -> Controllers -> EQS
        //   -> BehaviorTrees -> Navmesh -> Volumetric -> Plugins -> Destruction -> VFX -> Transforms -> LateScripts
        //   -> AudioEmitters -> ImGuiDraw -> Render
        // Only SunSync and Ocean (Shared) overlap each other, inside the PhysicsKick -> PhysicsSync window where the
        // Jolt step job is in flight (neither touches Jolt). Work that needs only the previous frame and must not
        // overlap anything at all is an exclusive stage. A refused compile throws: the editor must never run a frame
        // graph that failed its check.

        // VK-1820: NOT a graph task. A scene load, clear, Play->Stop restore or additive load creates and
        // destroys entities and EnTT pools; as a root task it ran beside Plugins, AssetLifecycle, WorldSector,
        // Input, WindowState and Destruction, and RTSGameplay's fog view creating its pool in the same frame as
        // the startup load corrupted the registry's pool map. The exclusive stage runs first inside execute(),
        // on the main thread (after the MCP drain), before any task starts. Never name it in an
        // addDependency.
        frameTaskGraph->addExclusiveStage("Scene", [this]() {
            if (sceneService) sceneService->update();
        });

        // Exclusive stage: a resize recreates the swapchain and the render targets (device waitIdle) through the
        // WindowResizedNotification handler, which must not run from a worker beside other tasks.
        frameTaskGraph->addExclusiveStage("WindowState", [this]() {
            if (windowStateService) windowStateService->update();
        });

        // VK-1588 / VK-1824: exclusive stage, on the main thread. WorldSectorServiceImpl::update() spawns and
        // destroys sector entities (deserializing any component type) through SectorEntityLoader, loads and unloads
        // HLOD proxies, adds and removes Jolt bodies, and touches the ResourceLoadScheduler singleton. Pinned to the
        // main thread as a task it still overlapped the worker tasks (and the Jolt step); as a stage nothing else
        // runs. It needs only the previous frame's data (the camera position from ViewPort / Transforms) and never
        // blocks per frame.
        frameTaskGraph->addExclusiveStage("WorldSector", [this]() {
            if (worldSectorService) worldSectorService->update();
            if (behaviorTreePlayModeHandler) behaviorTreePlayModeHandler->update();
        });

        // Exclusive stage: AssetLifecycleManager::tick publishes AssetReleaseReadyNotification, whose subscribers
        // release GPU resources, unload audio buffers (the audio backend is unsafe from a worker, VK-1330) and evict
        // physics shapes. After WorldSector, so releases caused by a sector unload happen this frame.
        frameTaskGraph->addExclusiveStage("AssetLifecycle", [this]() {
            if (assetLifecycleService) {
                float dt = static_cast<float>(engineTime::Timer::getDeltaTime());
                assetLifecycleService->update(dt);
            }
        });

        // Exclusive stage: destroying a render texture waits for the GPU and frees ImGui descriptors, so the render
        // thread must be idle and this frame's ImGui not drawn yet. Last, after everything that destroys entities.
        frameTaskGraph->addExclusiveStage("RenderTextures", [this]() {
            if (renderTexturePlayModeHandler) renderTexturePlayModeHandler->syncWithComponents();
        });

        // Structural: in Play, key and mouse notifications call script onActionPressed/onActionReleased inline
        // (ScriptInputActionEventBridge).
        frameTaskGraph->addTask("Input", services::RegistryAccess::Structural, [this]() {
            if (inputService) inputService->update();
        });

        // Gameplay tasks gate on isGameTimeActive(): false when paused without a
        // pending step or when time-scale is 0, so a single predicate unifies
        // pause + step + scale==0. They also use getGameDeltaTime() so slow-mo /
        // fast-forward scales gameplay without touching editor camera/UI/render pacing.
        //
        // Structural: creates vehicles and physics animations for new prefab roots, then starts the Jolt step job
        // (joined in PhysicsSync).
        frameTaskGraph->addTask("PhysicsKick", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && physicsPlayModeHandler) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                physicsPlayModeHandler->kickUpdate(dt);
            }
        });

        // Structural: dispatches contacts (script collision callbacks, the destruction collision handler deletes
        // entities), water events and script fixedUpdate.
        frameTaskGraph->addTask("PhysicsSync", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && physicsPlayModeHandler) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                physicsPlayModeHandler->syncUpdate(dt);
            }
        });

        // VK-1822: Structural (creates and deletes fragment entities, adds and removes Jolt bodies). After Plugins:
        // the Jolt step is joined, every trigger of this frame (contacts, Scripts, BehaviorTrees, Plugins) has queued
        // its fragments, and VFX and Transforms see them in the same frame. spawnFragments deletes the source entity
        // at once, so running this before the trigger would leave a frame with neither the object nor its fragments.
        frameTaskGraph->addTask("Destruction", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && destructionService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                destructionService->update(dt);
            }
        });

        frameTaskGraph->addTask("Scripts", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && scriptingService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                // Safety net: a catchable mType (interpreter) error in any script
                // is logged and play mode continues, instead of killing the editor.
                // Native JIT faults still go to the crash handler (see CrashHandler).
                try { scriptingService->updateScripts(dt); }
                catch (const std::exception& e) { vfLogError("[Script] updateScripts threw: {}", e.what()); }
            }
        });

        frameTaskGraph->addTask("Controllers", services::RegistryAccess::Shared, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && controllerService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                controllerService->applyControllerMovement(dt);
            }
        });

        // VK-1660: harvest finished EQS queries before the behavior trees poll them. Ordered after
        // Controllers (WorldSector, which spawns / destroys entities, is an exclusive stage). A throw in a
        // frame task terminates the editor, so the update is guarded.
        frameTaskGraph->addTask("EQS", services::RegistryAccess::Shared, [this]() {
            if (eqsService) {
                // Queued queries run only while gameplay runs (pause / step / scale, like the agents);
                // the debug overlay counts down on raw dt in every mode.
                float dt = static_cast<float>(engineTime::Timer::getDeltaTime());
                bool simulate = editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive();
                try { eqsService->update(dt, simulate); }
                catch (const std::exception& e) { vfLogError("[EQS] update threw: {}", e.what()); }
            }
        });

        // Structural: a ScriptTask node runs mType with every entity native.
        frameTaskGraph->addTask("BehaviorTrees", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && behaviorTreeService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                behaviorTreeService->updateAll(dt);
            }
        });

        // VK-1657: the only VFX tick of the frame (Weather no longer ticks the provider itself).
        // Structural: particle events and combo cues call script callbacks inline (ScriptVFXEventBridge).
        frameTaskGraph->addTask("VFX", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode()) {
                if (!engineTime::Timer::isGameTimeActive()) {
                    return;
                }
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                if (vfxPlayModeHandler) {
                    vfxPlayModeHandler->update(dt);
                }
                // VK-1425: step running combos and drain queued animation-event triggers (after the
                // per-instance handler so child Create/Play/SetTransform run before UpdateVFXRuntime).
                if (vfxSequencePlayModeHandler) {
                    vfxSequencePlayModeHandler->update(dt);
                }
                if (vfxRuntimeService) {
                    services::events::vfxruntime::UpdateVFXRuntimeCommand cmd;
                    cmd.deltaTime = dt;
                    events::EventDispatcher::instance().execute(cmd);
                }
                return;
            }

            // Edit mode, raw dt: previews and edit-mode weather animate at normal speed.
            if (!vfxRuntimeService) {
                return;
            }
            // VK-1657: destroy what Play left behind first. Deferred to here because a fatal-script Stop used to
            // publish Play->Edit after execute(), while the render thread was busy; that Stop now runs at the top
            // of the next frame callback, but the purge stays in this one place, with the VFX tick.
            vfxRuntimeService->purgeTransientIfPending();
            float dt = static_cast<float>(engineTime::Timer::getDeltaTime());
            if (vfxEditPreviewHandler) {
                vfxEditPreviewHandler->update(dt);
            }
            // Idle when nothing exists: the provider update also gathers colliders / terrain.
            if (vfxRuntimeService->instanceCount() > 0) {
                services::events::vfxruntime::UpdateVFXRuntimeCommand cmd;
                cmd.deltaTime = dt;
                events::EventDispatcher::instance().execute(cmd);
            }
        });

        // Streaming/bake portions run in edit mode too (world baker, tile preview);
        // only the crowd agent simulation is play-mode gated.
        // Structural: in Play, agent arrival / blocked notifications call scripts inline
        // (ScriptNavigationEventBridge); in edit mode a finished world bake adds the NavmeshComponent.
        frameTaskGraph->addTask("Navmesh", services::RegistryAccess::Structural, [this]() {
            if (navmeshService) {
                // VK-1931: paused Play is still Play (no tile written to disk, no world bake); its game delta of 0
                // only holds the agents.
                const bool playing = editorModeService && editorModeService->isPlayMode();
                const float gameDelta = playing ? static_cast<float>(engineTime::Timer::getGameDeltaTime()) : 0.0f;
                navmeshService->update(playing, gameDelta);
            }
        });

        // VK-1660: volumetric navigation. Bakes are harvested in every mode; flying agents move on game time (like
        // the navmesh agents), a shown path counts down on raw dt. After Navmesh, so the behavior trees' destinations
        // of this frame are in; before Transforms, which propagates the agents' moves. Guarded like EQS.
        frameTaskGraph->addTask("Volumetric", services::RegistryAccess::Shared, [this]() {
            if (volumetricNavService) {
                const float realDelta = static_cast<float>(engineTime::Timer::getDeltaTime());
                const bool playing = editorModeService && editorModeService->isPlayMode();
                const float gameDelta = playing ? static_cast<float>(engineTime::Timer::getGameDeltaTime()) : 0.0f;
                try { volumetricNavService->update(realDelta, gameDelta); }
                catch (const std::exception& e) { vfLogError("[VolumetricNav] update threw: {}", e.what()); }
            }
        });

        // VK-1330 / VK-1333: an "AudioListener" task used to live here that
        // called audioSceneUpdater->updateListenerFromPrimaryCamera() every
        // frame in Play mode. Multi-task layers in the FrameTaskGraph dispatch
        // tasks onto enkiTS workers, and the audio backend
        // (SetListenerPositionCommand -> AudioServiceImpl -> AudioAdapter ->
        // AudioController::commandQueue) is not safe to invoke from a worker
        // thread - doing so aborts under MSVC's CRT debug runtime as soon as
        // a scene camera becomes primary.
        //
        // In the editor, ViewPort::updateRendererCameras already dispatches
        // SetListenerPositionCommand every frame from the ImGuiDraw task,
        // which sits in a single-task layer and therefore runs on the main
        // thread. The AudioListener task was strictly redundant here, so the
        // fix is simply to remove it. Runtime keeps its own AudioListener
        // task because it has no ViewPort to do the work.
        //
        // VK-1505: emitter following (updateEmitters) is independent of the
        // listener - it re-syncs each playing 3D source from its entity's world
        // transform - so it lives in its own main-thread-pinned task below.
        // Reverb-zone tracking is restored separately via a
        // CameraPositionUpdatedNotification subscription in EditorServiceBootstrap
        // (same authoritative viewport position ViewPort already dispatches).
        frameTaskGraph->addTask("AudioEmitters", services::RegistryAccess::Shared, [this]() {
            if (audioSceneUpdater) {
                audioSceneUpdater->updateEmitters(
                    static_cast<float>(engineTime::Timer::getGameDeltaTime()));
            }
        }, threading::JobPriority::NORMAL, /*mainThread=*/true);

        // Structural: weather state, zone enter/exit and lightning notifications call script callbacks inline
        // (ScriptWeatherEventBridge).
        frameTaskGraph->addTask("Weather", services::RegistryAccess::Structural, [this]() {
            events::weather::UpdateWeatherCommand cmd;
            cmd.deltaTime = worldDelta(editorModeService && editorModeService->isPlayMode());
            events::EventDispatcher::instance().execute(cmd);
        });

        // VK-1566: advance the day-night cycle + rotate the sun entity BEFORE the Transforms
        // bake so the sky, sun color, and shadows read the same fresh angles. Ordered after
        // Weather (which may itself write atmosphere settings) and before Transforms.
        //
        // Gameplay-gated, unlike Weather: when cycleControlsSunEntity is set this WRITES the sun
        // entity's TransformComponent. Running it in edit mode would rotate the authored
        // directional light continuously and bake whatever angle the clock reached into the next
        // save. dt == 0.0f makes tickDayNightAndSyncSun a no-op via its own deltaTime guard.
        frameTaskGraph->addTask("SunSync", services::RegistryAccess::Shared, [this]() {
            const bool gameplayActive = editorModeService &&
                editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive();
            float dt = gameplayActive
                ? static_cast<float>(engineTime::Timer::getGameDeltaTime())
                : 0.0f;
            events::atmosphere::UpdateDayNightCommand cmd;
            cmd.deltaTime = dt;
            events::EventDispatcher::instance().execute(cmd);
        });

        frameTaskGraph->addTask("Ocean", services::RegistryAccess::Shared, [this]() {
            events::ocean::UpdateOceanCommand cmd;
            cmd.deltaTime = worldDelta(editorModeService && editorModeService->isPlayMode());
            events::EventDispatcher::instance().execute(cmd);
        });

        // VK-1823: Structural (plugin code cannot be audited; HexTerrain and PluginAPITest create and destroy
        // entities, GAS shares state with its script natives). After Volumetric, so it never overlaps the gameplay
        // chain and the fog / GAS see this frame's movement.
        frameTaskGraph->addTask("Plugins", services::RegistryAccess::Structural, [this]() {
            if (pluginManager) {
                // VK-816: dt is the scaled GAME delta DURING PLAY (matches the
                // Runtime path) and 0 in edit / paused / time-scale==0. Gated on
                // isPlayMode() like the other gameplay tasks because
                // getGameDeltaTime() alone is nonzero in edit mode whenever the
                // editor clock runs. dt-driven plugins (GAS effects/cooldowns/
                // input) therefore run only while gameplay advances; dt-agnostic
                // plugins (e.g. RTSGameplay fog) still tick every frame and
                // ignore dt.
                const bool gameplayActive = editorModeService &&
                    editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive();
                float dt = gameplayActive
                    ? static_cast<float>(engineTime::Timer::getGameDeltaTime())
                    : 0.0f;
                pluginManager->updateAll(dt);
            }
        });

        // Weather runs after the input callbacks and before physics (it calls scripts, so it is on the chain).
        frameTaskGraph->addDependency("Weather", "Input");
        frameTaskGraph->addDependency("PhysicsKick", "Input");
        frameTaskGraph->addDependency("PhysicsKick", "Weather");
        // SunSync and Ocean overlap each other and the Jolt step job, never a Structural task.
        frameTaskGraph->addDependency("SunSync", "Weather");
        frameTaskGraph->addDependency("SunSync", "PhysicsKick");
        frameTaskGraph->addDependency("Ocean", "Weather");
        frameTaskGraph->addDependency("Ocean", "PhysicsKick");
        frameTaskGraph->addDependency("PhysicsSync", "PhysicsKick");
        frameTaskGraph->addDependency("PhysicsSync", "SunSync");
        frameTaskGraph->addDependency("PhysicsSync", "Ocean");
        frameTaskGraph->addDependency("Scripts", "PhysicsSync");
        frameTaskGraph->addDependency("Controllers", "Scripts");
        frameTaskGraph->addDependency("EQS", "Controllers");
        frameTaskGraph->addDependency("BehaviorTrees", "Controllers");
        frameTaskGraph->addDependency("BehaviorTrees", "EQS");
        frameTaskGraph->addDependency("Navmesh", "BehaviorTrees");
        frameTaskGraph->addDependency("Volumetric", "Navmesh");
        // VK-1823 / VK-1822: Plugins, then Destruction, at the end of the gameplay chain.
        frameTaskGraph->addDependency("Plugins", "Volumetric");
        frameTaskGraph->addDependency("Destruction", "Plugins");
        frameTaskGraph->addDependency("VFX", "Scripts");
        // VK-1657: Weather creates/drives the precipitation instance the VFX tick then advances;
        // Plugins and Destruction write EnTT / spawn effects the VFX task reads.
        frameTaskGraph->addDependency("VFX", "Weather");
        frameTaskGraph->addDependency("VFX", "Plugins");
        frameTaskGraph->addDependency("VFX", "Destruction");

        auto sceneGraphFn = bootstrap->getSceneGraphUpdateFn();
        // Structural: SceneGraphSystem::updateWorldTransforms emplaces a WorldTransformComponent on every entity
        // that lacks one.
        frameTaskGraph->addTask("Transforms", services::RegistryAccess::Structural, [sceneGraphFn]() {
            if (sceneGraphFn) sceneGraphFn();
        });

        frameTaskGraph->addTask("LateScripts", services::RegistryAccess::Structural, [this]() {
            if (editorModeService && editorModeService->isPlayMode() && engineTime::Timer::isGameTimeActive() && scriptingService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                try { scriptingService->lateUpdateScripts(dt); }
                catch (const std::exception& e) { vfLogError("[Script] lateUpdateScripts threw: {}", e.what()); }
            }
        });

        auto imguiDrawFn = bootstrap->getImguiDrawFn();
        // MUST run on the main thread. imguiDrawFn() calls MainLoop::newFrame() ->
        // ImGui_ImplGlfw_NewFrame() -> GLFW window functions (e.g.
        // _glfwSetWindowMousePassthroughWin32), which Windows marshals via SendMessage
        // to the thread that owns the window (the main thread). It also dispatches the
        // audio listener command (ViewPort::updateRendererCameras), unsafe off-thread.
        // Pre-VK-1385 this ran on the main thread only because it was the lone task in
        // its barrier layer; with native dependencies (no layers) a worker would pick it
        // up and deadlock against the main thread parked in TaskGraph::execute(). Pinning
        // to thread 0 makes the main thread run it itself while it waits on the terminal.
        // Structural: editor windows delete, duplicate, paste and instantiate entities.
        frameTaskGraph->addTask("ImGuiDraw", services::RegistryAccess::Structural, [imguiDrawFn]() {
            if (!imguiDrawFn) {
                threading::EditorTaskStats::imguiDrawDurationNs.store(0, std::memory_order_relaxed);
                return;
            }
            const auto start = std::chrono::steady_clock::now();
            imguiDrawFn();
            const auto end = std::chrono::steady_clock::now();
            threading::EditorTaskStats::imguiDrawDurationNs.store(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()),
                std::memory_order_relaxed);
        }, threading::JobPriority::NORMAL, /*mainThread=*/true);

        // The render handoff: FrameSynchronizer::endFrame() wakes the render thread, which walks the scene and the
        // terrain grids until the next frame begins. Nothing may depend on it.
        auto renderFn = bootstrap->getRenderFn();
        frameTaskGraph->addRenderHandoff("Render", [renderFn]() {
            if (renderFn) renderFn();
        });

        frameTaskGraph->addDependency("Transforms", "Weather");
        frameTaskGraph->addDependency("Transforms", "SunSync");
        frameTaskGraph->addDependency("Transforms", "BehaviorTrees");
        frameTaskGraph->addDependency("Transforms", "Navmesh");
        frameTaskGraph->addDependency("Transforms", "Volumetric");
        frameTaskGraph->addDependency("Transforms", "VFX");
        frameTaskGraph->addDependency("Transforms", "Plugins");
        frameTaskGraph->addDependency("Transforms", "Destruction");
        frameTaskGraph->addDependency("LateScripts", "Transforms");
        // VK-1505: emitters must read up-to-date WorldTransformComponents. After LateScripts, which can create and
        // destroy entities (and AudioSource3D components) while the emitters iterate them.
        frameTaskGraph->addDependency("AudioEmitters", "Transforms");
        frameTaskGraph->addDependency("AudioEmitters", "LateScripts");
        frameTaskGraph->addDependency("ImGuiDraw", "LateScripts");
        // VK-1658: the Ocean task (a worker) writes the OceanComponent and oceanConfig (sea-state
        // transitions, weather). It must finish before ImGuiDraw, where the Ocean window and Ctrl+Z
        // write the same state, and so before Render wakes the render thread, which reads it.
        frameTaskGraph->addDependency("ImGuiDraw", "Ocean");
        // Both run on the main thread, but a pinned task can still start inside another one that waits (enkiTS runs
        // pinned tasks first while waiting), so they are ordered explicitly; AudioEmitters also finishes before
        // Render wakes the render thread.
        frameTaskGraph->addDependency("ImGuiDraw", "AudioEmitters");
        frameTaskGraph->addDependency("Render", "ImGuiDraw");

        if (!frameTaskGraph->compile()) {
            throw std::logic_error("[FrameTaskGraph] The editor frame task graph refused to compile "
                "(see the [FrameTaskGraph] errors above)");
        }
        frameTaskGraph->registerEventHandlers();
    }
}
