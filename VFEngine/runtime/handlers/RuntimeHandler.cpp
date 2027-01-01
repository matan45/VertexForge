#include "print/Log.hpp"
#include "RuntimeHandler.hpp"
#include "runtime/RuntimeBootstrap.hpp"
#include "impl/project/SceneServiceImpl.hpp"
#include "impl/render/RuntimeRenderServiceImpl.hpp"
#include "impl/input/InputServiceImpl.hpp"
#include "impl/input/ActionMappingServiceImpl.hpp"
#include "impl/editor/WindowStateServiceImpl.hpp"
#include "impl/audio/AudioServiceImpl.hpp"
#include "impl/scripting/ScriptingServiceImpl.hpp"
#include "impl/project/ProjectServiceImpl.hpp"
#include "impl/scene/TerrainService.hpp"
#include "impl/scene/OceanService.hpp"
#include "impl/weather/WeatherServiceImpl.hpp"
#include "impl/destruction/DestructionServiceImpl.hpp"
#include "impl/physics/PhysicsServiceImpl.hpp"
#include "impl/physics/PhysicsAnimationServiceImpl.hpp"
#include "impl/navmesh/NavmeshServiceImpl.hpp"
#include "impl/volumetric/VolumetricNavServiceImpl.hpp"
#include "providers/physics/IPhysicsProvider.hpp"
#include "impl/physics/PhysicsPlayModeHandler.hpp"
#include "impl/physics/ControllerServiceImpl.hpp"
#include "../audio/AudioSceneUpdater.hpp"
#include "../audio/ReverbZoneManager.hpp"
#include "../adapters/terrain/TerrainRenderAdapter.hpp"
#include "../adapters/terrain/OceanRenderAdapter.hpp"
#include "impl/render/RenderTextureServiceImpl.hpp"
#include "impl/render/RenderTexturePlayModeHandler.hpp"
#include "impl/render/DebugDrawServiceImpl.hpp"
#include "impl/render/PluginTextureServiceImpl.hpp"
#include "impl/lifecycle/AssetLifecycleServiceImpl.hpp"
#include "impl/world/WorldSectorServiceImpl.hpp"
#include "impl/ai/BehaviorTreeServiceImpl.hpp"
#include "impl/ai/BehaviorTreePlayModeHandler.hpp"
#include "impl/ai/EQSServiceImpl.hpp"
#include "impl/input/RuntimePickerServiceImpl.hpp"
#include "impl/time/TimeServiceImpl.hpp"
#include "impl/save/ConfigService.hpp"
#include "impl/save/SaveService.hpp"
#include "impl/vfx/VFXPlayModeHandler.hpp"
#include "impl/vfx/VFXRuntimeServiceImpl.hpp"
#include "impl/vfx/VFXSequencePlayModeHandler.hpp"
#include "impl/vfx/VFXSequenceRuntimeServiceImpl.hpp"
#include "events/EventDispatcher.hpp"
#include "events/audio/AudioSettingsEvents.hpp"
#include "events/project/ApplicationEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/project/SceneEvents.hpp"
#include "events/weather/WeatherEvents.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "events/render/AtmosphereEvents.hpp"
#include "resource/PathResolver.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "cpumem/CpuMemoryManager.hpp"
#include <filesystem>
#include <stdexcept>
#include "time/Timer.hpp"
#include "core/PluginManager.hpp"
#include "api/PluginVersion.hpp"
#include "impl/threading/FrameTaskGraph.hpp"
#include "impl/common/VfsBridge.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/PrimaryCamera.hpp"
#include "components/CoreComponents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/render/RuntimeRenderSettingsApply.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/save/ConfigEvents.hpp"
#include "events/vfx/VFXRuntimeEvents.hpp"
#include "events/animation/AnimationBudgetEvents.hpp"
#include "types/RenderSettingsConfig.hpp"
#include "math/TransformUtils.hpp"

namespace handlers {

namespace {
    // VK-1534: re-apply the persisted per-user graphics override on top of a scene's
    // just-applied baked settings. Reads gfx.* from config.json; if the player never
    // chose a preset (sentinel -1) it leaves the scene-baked settings untouched. Mirrors
    // the runtime apply set in core/adapters/api/GraphicsAPI.cpp (ApplyShadowSettings +
    // display + VFX/anim LOD only — NOT post-process/atmosphere/cloud, which would
    // clobber the scene-authored look).
    void applyPersistedGraphicsOverride()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        events::save::GetConfigIntQuery presetQ;
        presetQ.key = "gfx.preset";
        presetQ.defaultValue = -1;
        int64_t preset = dispatcher.query(presetQ);
        if (preset < 0)
            return;

        events::save::GetConfigIntQuery presentQ;
        presentQ.key = "gfx.presentMode";
        presentQ.defaultValue = static_cast<int64_t>(static_cast<int>(types::PresentMode::Mailbox));
        events::save::GetConfigIntQuery msaaQ;
        msaaQ.key = "gfx.msaa";
        msaaQ.defaultValue = static_cast<int64_t>(static_cast<int>(types::MsaaSamples::Off));

        types::RenderSettings s = types::buildFromConfig(
            static_cast<int>(preset),
            static_cast<int>(dispatcher.query(presentQ)),
            static_cast<int>(dispatcher.query(msaaQ)));

        services::render::applyRuntimeRenderSettings(dispatcher, s);
    }
}

    RuntimeHandler::RuntimeHandler(std::filesystem::path gameStateRoot)
        : bootstrap(std::make_unique<core::RuntimeBootstrap>())
        , gameStateRoot(std::move(gameStateRoot)) {}

    RuntimeHandler::~RuntimeHandler() = default;

    void RuntimeHandler::init() {
        resource::PathResolver::initialize();
        resource::VirtualFileSystem::instance().initialize();
        services::configureVfsBridges();
        bootstrap->init();

        // Runtime is always in play mode - hide editor-only overlays (grid, gizmos, etc.)
        if (auto* offScreen = bootstrap->getOffScreenProvider())
        {
            offScreen->setPlayMode(true);
        }

        initializeServices();

        // VK-1434 fix: the CPU-memory pre-load gate is ACTIVE in shipped games (8 GiB
        // default, CpuMemoryManager::kDefaultBudgetBytes). The Runtime previously never
        // coordinated the AssetLifecycleManager eviction budget, so a streamed world that
        // pushed the decoded total toward 8 GiB would close the gate with nothing to free
        // it (no eviction => newly entered sectors stall, permanently missing geometry).
        // Activate eviction at the same ceiling so the gate is reopenable under pressure.
        // Games can raise or disable (0) the cap via the AssetLifecycle/CpuMemory services.
        {
            const uint64_t cpuBudget = memory::CpuMemoryManager::instance().budget();
            resource::MemoryBudgetConfig budgetCfg =
                resource::AssetLifecycleManager::instance().getMemoryBudget();
            budgetCfg.totalBudgetBytes = static_cast<size_t>(cpuBudget);
            resource::AssetLifecycleManager::instance().setMemoryBudget(budgetCfg);
        }

        pluginManager = std::make_unique<plugin::PluginManager>(std::unordered_set<std::string>{
            std::string(plugin::capability::audio),
            std::string(plugin::capability::physics),
            std::string(plugin::capability::scripting),
            std::string(plugin::capability::terrain),
            std::string(plugin::capability::input),
            std::string(plugin::capability::navmesh),
            std::string(plugin::capability::vfx)
        });
        pluginManager->loadAll(plugin::PluginManager::resolvePluginsDirectory());
        pluginManager->initializeAll();

        // Build the frame task graph with dependency-based parallel execution
        buildFrameTaskGraph();

        bootstrap->setFrameCallback([this]() {
            frameTaskGraph->execute();

            // VK-1834: a script called App::quit(code) during this frame. The frame has finished; close the window
            // (the main loop ends after this iteration) and keep the code for main() to return.
            if (appQuitRequested.exchange(false, std::memory_order_acquire)) {
                exitCode = appQuitExitCode.load(std::memory_order_relaxed);
                vfLogInfo("[App] A script called App::quit({}): closing the game", exitCode);
                events::application::CloseCommand closeCmd;
                events::EventDispatcher::instance().execute(closeCmd);
            }
        });
        
        setupEventSubscriptions();
    }

    void RuntimeHandler::run() const {
        bootstrap->run();
    }

    void RuntimeHandler::cleanUp() {
        // VK-1839: first. The last frame callback's Render handoff woke the render thread, which may still walk EnTT
        // and the scene, and everything below removes bodies, destroys services and can delete entities (the editor
        // stops it first too). It lets a frame in flight finish, drops one kicked but not yet started, joins, then
        // waits for the GPU; bootstrap->cleanUp() stops it again, which finds no thread and only waits for the GPU.
        bootstrap->stopRenderThread();

        if (frameTaskGraph) {
            frameTaskGraph->unregisterEventHandlers();
            frameTaskGraph.reset();
        }

        pluginManager.reset();

        cleanupEventSubscriptions();

        // VK-1828: dropped before the Play->Edit publish below, so its ->Edit reset (a DeleteEntityCommand per fragment
        // and pooled fragment, and the effects reset) does not run at shutdown, where the registry goes anyway. Its
        // destructor only unsubscribes and unregisters its handlers.
        destructionService.reset();

        if (physicsPlayModeHandler || vfxPlayModeHandler || vfxSequencePlayModeHandler)
        {
            auto& dispatcher = events::EventDispatcher::instance();
            events::editor::EditorModeChangedNotification notification;
            notification.previousMode = services::EditorMode::Play;
            notification.currentMode = services::EditorMode::Edit;
            dispatcher.publish(notification);
        }

        vfxSequencePlayModeHandler.reset();
        vfxPlayModeHandler.reset();
        vfxSequenceRuntimeService.reset();
        vfxRuntimeService.reset();
        physicsPlayModeHandler.reset();
        renderTexturePlayModeHandler.reset();
        worldSectorService.reset();
        assetLifecycleService.reset();
        controllerService.reset();
        behaviorTreePlayModeHandler.reset();
        behaviorTreeService.reset();
        eqsService.reset(); // after the BT service: stopping trees cancels EQS queries
        ikComponentService.reset();
        physicsAnimationService.reset();
        physicsService.reset();
        navmeshService.reset();
        volumetricNavService.reset();
        weatherService.reset();
        oceanService.reset();
        terrainService.reset();
        projectService.reset();
        audioSceneUpdater.reset();
        audioService.reset();
        scriptingService.reset();
        // After the Play->Edit publish above (an onDestroy autosave still saves), before bootstrap->cleanUp()
        // (which destroys the scripting provider SaveService holds).
        saveService.reset();
        configService.reset();
        pluginTextureService.reset();
        renderTextureService.reset();
        debugDrawService.reset();
        runtimeRenderService = nullptr;
        renderService.reset();
        sceneService.reset();
        windowStateService.reset();
        actionMappingService.reset();
        inputService.reset();

        bootstrap->cleanUp();
    }

    bool RuntimeHandler::loadProject(const std::string& projectPath) {
        auto& dispatcher = events::EventDispatcher::instance();

        events::project::LoadProjectCommand loadCmd;
        loadCmd.filePath = projectPath;
        if (!dispatcher.execute(loadCmd)) {
            vfLogError("Failed to load project file: {}", projectPath);
            dispatcher.execute(events::scene::NewSceneCommand{});
            return false;
        }

        auto projectOpt = dispatcher.query(events::project::GetCurrentProjectQuery{});
        if (!projectOpt) {
            vfLogError("Failed to get project configuration");
            dispatcher.execute(events::scene::NewSceneCommand{});
            return false;
        }

        // Version-skew check: exported projects are stamped with the exporting
        // editor's plugin API version. A mismatch means the shipped plugin DLLs
        // were built against a different engine build and will be rejected.
        if (projectOpt->pluginApiVersion.has_value() &&
            *projectOpt->pluginApiVersion != plugin::VF_PLUGIN_API_VERSION) {
            vfLogWarning("This game was exported with plugin API v{} but the runtime expects v{} — "
                         "plugins may fail to load (re-export the game)",
                         *projectOpt->pluginApiVersion, plugin::VF_PLUGIN_API_VERSION);
        }

        // Set window title from project config
        bootstrap->setWindowTitle(projectOpt->projectName);

        // Try to load a window icon (.vfImage) from the assets folder (optional)
        if (!projectOpt->exeIconPath.empty())
        {
            std::filesystem::path iconBase =
                std::filesystem::path(projectOpt->workingDirectory) / projectOpt->exeIconPath;
            if (std::filesystem::exists(iconBase))
            {
                bootstrap->setWindowIcon(iconBase.string());
            }
            else
            {
                std::filesystem::path vfImageIcon = iconBase;
                vfImageIcon.replace_extension(".vfImage");
                if (std::filesystem::exists(vfImageIcon))
                {
                    bootstrap->setWindowIcon(vfImageIcon.string());
                }
            }
        }

        std::filesystem::path scenePath =
            std::filesystem::path(projectOpt->workingDirectory) / projectOpt->startupScene;

        if (!resource::VirtualFileSystem::instance().exists(scenePath.string())) {
            vfLogError("Startup scene not found: {}", scenePath.string());
            dispatcher.execute(events::scene::NewSceneCommand{});
            return false;
        }

        events::scene::LoadSceneCommand sceneCmd;
        sceneCmd.filePath = scenePath.string();
        if (!dispatcher.execute(sceneCmd)) {
            vfLogError("Failed to queue startup scene load: {}", scenePath.string());
            dispatcher.execute(events::scene::NewSceneCommand{});
            return false;
        }

        // Runtime play-mode handlers listen for EditorModeChangedNotification (the volumetric service gates its
        // flying agents on it, VK-1660).
        if (physicsPlayModeHandler || vfxPlayModeHandler || vfxSequencePlayModeHandler || volumetricNavService)
        {
            events::editor::EditorModeChangedNotification notification;
            notification.previousMode = services::EditorMode::Edit;
            notification.currentMode = services::EditorMode::Play;
            dispatcher.publish(notification);
        }

        return true;
    }

    void RuntimeHandler::initializeServices() {
        auto sceneServiceImpl = std::make_shared<services::SceneServiceImpl>(
            bootstrap->getSceneGraphSystem(),
            bootstrap->getAnimatorProvider(),
            bootstrap->getSocketProvider()
        );
        // Spread deferred scene loads across frames so a loading screen can
        // animate during transitions instead of the game hitching for one frame
        // (VK-1268). The render loop keeps presenting between spawn batches.
        // (Set on the concrete impl; not part of the ISceneService interface.)
        sceneServiceImpl->setIncrementalLoadBudget(64);
        sceneService = sceneServiceImpl;
        renderService = std::make_shared<services::RuntimeRenderServiceImpl>(
            bootstrap->getOffScreenProvider(),
            bootstrap->getPostProcessProvider()
        );
        inputService = std::make_shared<services::InputServiceImpl>(bootstrap->getWindow());
        actionMappingService = std::make_shared<services::ActionMappingServiceImpl>();
        windowStateService = std::make_shared<services::WindowStateServiceImpl>(bootstrap->getWindow());
        audioService = std::make_shared<services::AudioServiceImpl>(bootstrap->getAudioProvider());
        audioSceneUpdater = std::make_unique<core::audio::AudioSceneUpdater>();
        auto* reverbZoneMgr = static_cast<core::audio::ReverbZoneManager*>(
            bootstrap->getAudioProvider()->getReverbZoneManager());
        audioSceneUpdater->setReverbZoneManager(reverbZoneMgr);

        // VK-1506: cache the doppler teleport-guard speed from applied audio settings
        // (dispatched at scene load). Subscribed before the first scene loads.
        audioSettingsSubscription = events::ScopedSubscription(
            events::EventDispatcher::instance()
                .subscribe<events::audio::AudioSettingsChangedNotification>(
                    [this](const events::audio::AudioSettingsChangedNotification& n) {
                        if (audioSceneUpdater)
                            audioSceneUpdater->setMaxDopplerSpeed(n.maxDopplerSpeed);
                    }));

        scriptingService = std::make_shared<services::ScriptingServiceImpl>(
            bootstrap->getScriptingProvider(),
            bootstrap->getSceneGraphSystem()
        );

        projectService = std::make_shared<services::ProjectServiceImpl>();

        auto terrainServiceImpl = std::make_shared<services::TerrainService>(bootstrap->getSceneGraphSystem());
        terrainService = terrainServiceImpl;
        if (auto* terrainAdapter = bootstrap->getTerrainRenderAdapterInternal())
        {
            terrainAdapter->setTerrainService(terrainServiceImpl.get());
        }
        if (auto* physicsProvider = bootstrap->getPhysicsProvider())
        {
            terrainServiceImpl->setPhysicsProvider(physicsProvider);
        }

        auto oceanServiceImpl = std::make_shared<services::OceanService>(bootstrap->getSceneGraphSystem());
        oceanService = oceanServiceImpl;
        oceanServiceImpl->setPhysicsProvider(bootstrap->getPhysicsProvider());
        if (auto* oceanAdapter = bootstrap->getOceanRenderAdapterInternal())
        {
            oceanAdapter->setOceanService(oceanServiceImpl.get());
        }

        // Weather runs in shipped games too: scripts drive it (Weather natives) and the
        // ocean's weather-driven sea state queries it. Without this, both silently no-op
        // outside the editor.
        weatherService = std::make_shared<services::WeatherServiceImpl>(
            bootstrap->getVFXRuntimeProvider());

        // VK-1828: fracture, debris and destruction effects (mirrors the editor). Every command and query it sends
        // already has a Runtime handler.
        destructionService = std::make_shared<services::DestructionServiceImpl>();

        if (auto* physicsProvider = bootstrap->getPhysicsProvider())
        {
            physicsService = std::make_shared<services::PhysicsServiceImpl>(physicsProvider);
            physicsAnimationService = std::make_shared<services::PhysicsAnimationServiceImpl>(physicsProvider);
            physicsPlayModeHandler = std::make_unique<services::PhysicsPlayModeHandler>(physicsProvider);
            physicsPlayModeHandler->setOceanService(oceanServiceImpl.get());
            physicsPlayModeHandler->subscribeToEvents();

            // Wire script onFixedUpdate to run after each physics sub-step
            if (scriptingService)
            {
                physicsPlayModeHandler->setScriptFixedUpdateCallback([this](float fixedDt)
                {
                    // onFixedUpdate errors are reported per script inside (VK-1835); this catches a failure outside
                    // the hooks (a resumed coroutine, the registry): logged, and the game continues, like the Scripts
                    // and PostUpdate guards.
                    try { scriptingService->fixedUpdateScripts(fixedDt); }
                    catch (const std::exception& e) { vfLogError("[Script] fixedUpdateScripts threw: {}", e.what()); }
                });
            }
        }

        if (auto* navmeshProvider = bootstrap->getNavmeshProvider())
        {
            navmeshService = std::make_shared<services::NavmeshServiceImpl>(navmeshProvider);
        }

        // VK-1660: volumetric navigation was never constructed (every call threw). Bakes are refused in Play, so
        // the Runtime only loads the volumes its scenes saved and moves the flying agents.
        if (auto* volumetricProvider = bootstrap->getVolumetricNavProvider())
        {
            volumetricNavService = std::make_shared<services::VolumetricNavServiceImpl>(volumetricProvider);
        }

        controllerService = std::make_shared<services::ControllerServiceImpl>(bootstrap->getPhysicsProvider());

        if (auto* ikProvider = bootstrap->getIKProvider())
        {
            ikComponentService = std::make_shared<services::IKComponentService>(ikProvider);
        }

        renderTextureService = std::make_shared<services::RenderTextureServiceImpl>(
            bootstrap->getRenderTextureProvider()
        );

        debugDrawService = std::make_shared<services::DebugDrawServiceImpl>(
            bootstrap->getDebugDrawProvider()
        );

        assetLifecycleService = std::make_shared<services::AssetLifecycleServiceImpl>();

        worldSectorService = std::make_shared<services::WorldSectorServiceImpl>(
            bootstrap->getSceneGraphSystem()
        );

        behaviorTreeService = std::make_shared<services::BehaviorTreeServiceImpl>(
            bootstrap->getBehaviorTreeProvider()
        );

        // VK-1660: EQS was never constructed (an EnvironmentQuery node threw).
        if (auto* eqsProvider = bootstrap->getEQSProvider())
        {
            eqsService = std::make_shared<services::EQSServiceImpl>(eqsProvider);
        }

        runtimePickerService = std::make_shared<services::RuntimePickerServiceImpl>(
            bootstrap->getRuntimePickerProvider()
        );

        // Plugin world-mask / texture handlers (e.g. fog-of-war): plugins and scripts call
        // these in runtime too, so the handlers must be registered here — not just in the
        // editor — or WorldMask::sample and bindWorldMask throw at the dispatcher.
        pluginTextureService = std::make_shared<services::PluginTextureServiceImpl>(
            bootstrap->getPluginTextureProvider()
        );

        // Gameplay-time authority (VK-992): scripts drive global time scale / freeze
        // through this CQRS facade in the shipped game. Pure CPU state forwarding to
        // the engineTime::Timer statics — no provider/adapter needed.
        timeService = std::make_shared<services::TimeServiceImpl>();

        // VK-1534: JSON key/value store for the Config script natives and the persisted gfx.* graphics
        // settings. VK-1726: config.json and the save slots go in the game's state folder (per-user, or the
        // game's own folder for a portable build), never into an install folder a player cannot write.
        configService = std::make_unique<services::ConfigService>(gameStateRoot);
        saveService = std::make_unique<services::SaveService>(
            bootstrap->getSceneGraphSystem(),
            bootstrap->getScriptingProvider(),
            gameStateRoot
        );

        if (auto* btProvider = bootstrap->getBehaviorTreeProvider())
        {
            behaviorTreePlayModeHandler = std::make_unique<services::BehaviorTreePlayModeHandler>(btProvider);
            behaviorTreePlayModeHandler->subscribeToEvents();
        }

        if (auto* rttProvider = bootstrap->getRenderTextureProvider())
        {
            renderTexturePlayModeHandler = std::make_unique<services::RenderTexturePlayModeHandler>(rttProvider);
            renderTexturePlayModeHandler->subscribeToEvents();
        }

        if (auto* vfxProvider = bootstrap->getVFXRuntimeProvider())
        {
            vfxRuntimeService = std::make_unique<services::VFXRuntimeServiceImpl>(vfxProvider);
            vfxRuntimeService->registerEventHandlers();
            vfxPlayModeHandler = std::make_unique<services::VFXPlayModeHandler>(vfxProvider);
            vfxPlayModeHandler->subscribeToEvents();

            vfxSequenceRuntimeService = std::make_unique<services::VFXSequenceRuntimeServiceImpl>();
            vfxSequenceRuntimeService->registerEventHandlers();
            vfxSequencePlayModeHandler = std::make_unique<services::VFXSequencePlayModeHandler>();
            vfxSequencePlayModeHandler->subscribeToEvents();
        }

        runtimeRenderService = dynamic_cast<services::RuntimeRenderServiceImpl*>(renderService.get());
        if (runtimeRenderService)
        {
            runtimeRenderService->setPreOffscreenRenderCallback([this]()
            {
                if (renderTexturePlayModeHandler)
                {
                    float dt = static_cast<float>(engineTime::Timer::getDeltaTime());
                    renderTexturePlayModeHandler->update(dt);
                    renderTexturePlayModeHandler->showLatestImages();
                }
            });

            // VK-1673: the scene is rendered on the render thread, once the swapchain image is acquired, as in the
            // editor. PostUpdate used to render it on the main thread, into the images of the PREVIOUS acquire's
            // index, while the present blit read the ones of the new index. cleanUp joins the render thread before
            // it destroys the service.
            bootstrap->setPreRenderCallback([this]()
            {
                if (runtimeRenderService)
                {
                    runtimeRenderService->renderPreparedViewport();
                }
            });
        }

        sceneService->registerEventHandlers();
        projectService->registerEventHandlers();
        renderService->registerEventHandlers();
        inputService->registerEventHandlers();
        actionMappingService->registerEventHandlers();
        windowStateService->registerEventHandlers();
        static_cast<services::AudioServiceImpl*>(audioService.get())->registerEventHandlers();
        static_cast<services::ScriptingServiceImpl*>(scriptingService.get())->registerEventHandlers();
        terrainService->registerEventHandlers();
        oceanService->registerEventHandlers();
        weatherService->registerEventHandlers();
        destructionService->registerEventHandlers();
        if (physicsService)
        {
            physicsService->registerEventHandlers();
        }
        if (physicsAnimationService)
        {
            physicsAnimationService->registerEventHandlers();
        }
        if (navmeshService)
        {
            navmeshService->registerEventHandlers();
        }
        if (volumetricNavService)
        {
            volumetricNavService->registerEventHandlers();
        }
        renderTextureService->registerEventHandlers();
        debugDrawService->registerEventHandlers();
        assetLifecycleService->registerEventHandlers();
        worldSectorService->registerEventHandlers();
        controllerService->registerEventHandlers();
        behaviorTreeService->registerEventHandlers();
        if (eqsService)
        {
            eqsService->registerEventHandlers();
        }
        runtimePickerService->registerEventHandlers();
        pluginTextureService->registerEventHandlers();
        timeService->registerEventHandlers();
        configService->registerEventHandlers(events::EventDispatcher::instance());
        saveService->registerEventHandlers(events::EventDispatcher::instance());
        if (ikComponentService)
        {
            ikComponentService->registerEventHandlers();
        }
    }

    void RuntimeHandler::setupEventSubscriptions()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        resizeSubscription = dispatcher.subscribe<events::application::WindowResizedNotification>(
            [this](const events::application::WindowResizedNotification&) {
                bootstrap->triggerResize();
            });

        displaySettingsSubscription = dispatcher.subscribe<events::application::ApplyDisplaySettingsNotification>(
            [this](const events::application::ApplyDisplaySettingsNotification& n) {
                bootstrap->applyDisplaySettings(n.presentMode, n.msaa);
            });

        // VK-1534: the startup scene load is deferred/incremental — ScenePersistenceService
        // ::finishLoad applies the scene-baked RenderSettings and publishes SceneLoaded LAST.
        // Re-applying the persisted gfx.* override here (after the baked apply) makes the
        // player's saved choice win, on boot and on every subsequent scene transition.
        sceneLoadedSubscription = dispatcher.subscribe<events::scene::SceneLoadedNotification>(
            [](const events::scene::SceneLoadedNotification&) {
                applyPersistedGraphicsOverride();
            });

        // VK-1834: App::quit from a script. Runs on the frame-task worker that runs the script: record only; the
        // frame callback closes the game once the frame has finished.
        dispatcher.registerCommandHandler<events::application::RequestAppQuitCommand>(
            [this](const events::application::RequestAppQuitCommand& cmd) {
                appQuitExitCode.store(cmd.exitCode, std::memory_order_relaxed);
                appQuitRequested.store(true, std::memory_order_release);
            });
    }

    void RuntimeHandler::cleanupEventSubscriptions()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        if (resizeSubscription.isValid()) {
            dispatcher.unsubscribe(resizeSubscription);
            resizeSubscription = {};
        }

        if (displaySettingsSubscription.isValid()) {
            dispatcher.unsubscribe(displaySettingsSubscription);
            displaySettingsSubscription = {};
        }

        if (sceneLoadedSubscription.isValid()) {
            dispatcher.unsubscribe(sceneLoadedSubscription);
            sceneLoadedSubscription = {};
        }

        dispatcher.unregisterCommandHandler<events::application::RequestAppQuitCommand>();
    }

    void RuntimeHandler::buildFrameTaskGraph()
    {
        frameTaskGraph = std::make_unique<services::FrameTaskGraph>();

        // Runtime is always in play mode - all tasks are unconditional

        // VK-1822..1826: every task states its RegistryAccess and compile() refuses a Structural task that is
        // unordered with another task touching the registry (see the editor's note in EditorFrameTaskGraph). Every
        // Structural task sits on one chain:
        //   Input -> Weather -> PhysicsKick -> {SunSync | Ocean} -> PhysicsSync -> Scripts -> Controllers -> EQS
        //   -> BehaviorTrees -> Navmesh -> Volumetric -> Plugins -> Destruction -> VFX -> Transforms -> PostUpdate
        //   -> AudioListener -> AudioEmitters -> Render
        // A refused compile throws.

        // VK-1820: NOT a graph task (see the editor's note in EditorFrameTaskGraph). The incremental load
        // creates entities and EnTT pools every loading frame, which raced Plugins, AssetLifecycle,
        // WorldSector, Input and WindowState as a root task. The exclusive stage runs first inside execute(),
        // on the main thread, before any task starts; Scripts still runs after it. Never name it in an
        // addDependency.
        frameTaskGraph->addExclusiveStage("Scene", [this]() {
            if (sceneService) sceneService->update();
        });

        // Exclusive stage: a resize recreates the swapchain and the render targets through the
        // WindowResizedNotification handler, which must not run from a worker beside other tasks.
        frameTaskGraph->addExclusiveStage("WindowState", [this]() {
            if (windowStateService) windowStateService->update();
        });

        // VK-1588 / VK-1824: exclusive stage. WorldSectorServiceImpl::update() spawns/destroys sector entities,
        // loads/unloads HLOD proxies and adds/removes Jolt bodies (see the editor's note in EditorFrameTaskGraph).
        frameTaskGraph->addExclusiveStage("WorldSector", [this]() {
            if (worldSectorService) worldSectorService->update();
            if (behaviorTreePlayModeHandler) behaviorTreePlayModeHandler->update();
        });

        // Exclusive stage: AssetReleaseReadyNotification's subscribers release GPU resources, unload audio buffers
        // (unsafe from a worker, VK-1330) and evict physics shapes. After WorldSector, so releases caused by a
        // sector unload happen this frame.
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

        // Structural: key and mouse notifications call script action callbacks inline (ScriptInputActionEventBridge).
        frameTaskGraph->addTask("Input", services::RegistryAccess::Structural, [this]() {
            if (inputService) inputService->update();
        });

        // VK-992: gameplay tasks gate on isGameTimeActive() (false when time-scale is
        // 0 or frozen) and use getGameDeltaTime() so slow-mo / freeze scales gameplay
        // without touching input/window/camera/render pacing. Runtime is always in
        // play mode, so the gate is just isGameTimeActive() (no isPlayMode check).
        frameTaskGraph->addTask("PhysicsKick", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && physicsPlayModeHandler) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                physicsPlayModeHandler->kickUpdate(dt);
            }
        });

        frameTaskGraph->addTask("PhysicsSync", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && physicsPlayModeHandler) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                physicsPlayModeHandler->syncUpdate(dt);
            }
        });

        frameTaskGraph->addTask("Scripts", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && scriptingService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                // Safety net: a catchable mType (interpreter) error in any script
                // is logged and the game continues. Native JIT faults still go to
                // the crash handler (see CrashHandler).
                try { scriptingService->updateScripts(dt); }
                catch (const std::exception& e) { vfLogError("[Script] updateScripts threw: {}", e.what()); }
            }
        });

        // VK-1657: the only VFX tick of the frame (Weather no longer ticks the provider itself),
        // dispatched after both handlers so instances they create this frame simulate this frame.
        // Structural: particle events and combo cues call script callbacks inline (ScriptVFXEventBridge).
        frameTaskGraph->addTask("VFX", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && vfxPlayModeHandler) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                vfxPlayModeHandler->update(dt);
                if (vfxSequencePlayModeHandler) {
                    vfxSequencePlayModeHandler->update(dt);
                }
                if (vfxRuntimeService) {
                    services::events::vfxruntime::UpdateVFXRuntimeCommand cmd;
                    cmd.deltaTime = dt;
                    events::EventDispatcher::instance().execute(cmd);
                }
            }
        });

        frameTaskGraph->addTask("Controllers", services::RegistryAccess::Shared, [this]() {
            if (engineTime::Timer::isGameTimeActive() && controllerService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                controllerService->applyControllerMovement(dt);
            }
        });

        // VK-1660: harvest finished EQS queries before the behavior trees poll them (mirrors the editor).
        frameTaskGraph->addTask("EQS", services::RegistryAccess::Shared, [this]() {
            if (eqsService) {
                // Queued queries follow isGameTimeActive() (slow-mo / freeze); the overlay uses raw dt.
                // Mirrors editor.
                float dt = static_cast<float>(engineTime::Timer::getDeltaTime());
                try { eqsService->update(dt, engineTime::Timer::isGameTimeActive()); }
                catch (const std::exception& e) { vfLogError("[EQS] update threw: {}", e.what()); }
            }
        });

        // Structural: a ScriptTask node runs mType with every entity native.
        frameTaskGraph->addTask("BehaviorTrees", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && behaviorTreeService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                behaviorTreeService->updateAll(dt);
            }
        });

        // Structural: agent arrival / blocked notifications call scripts inline (ScriptNavigationEventBridge).
        frameTaskGraph->addTask("Navmesh", services::RegistryAccess::Structural, [this]() {
            if (navmeshService) {
                // VK-1931: always Play here, also while paused (no tile written to disk); a game delta of 0 only
                // holds the agents. Mirrors editor.
                navmeshService->update(true, static_cast<float>(engineTime::Timer::getGameDeltaTime()));
            }
        });

        // VK-1660: volumetric navigation - flying agents move on game time, a shown path counts down on raw dt
        // (mirrors the editor's task: after Navmesh, before Transforms; guarded like EQS).
        frameTaskGraph->addTask("Volumetric", services::RegistryAccess::Shared, [this]() {
            if (volumetricNavService) {
                const float realDelta = static_cast<float>(engineTime::Timer::getDeltaTime());
                const float gameDelta = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                try { volumetricNavService->update(realDelta, gameDelta); }
                catch (const std::exception& e) { vfLogError("[VolumetricNav] update threw: {}", e.what()); }
            }
        });

        // Pinned to the main thread: updateListenerFromPrimaryCamera() dispatches
        // SetListenerPositionCommand into the audio command queue, which is not safe to
        // invoke from an enkiTS worker (see the editor's note in EditorFrameTaskGraph).
        // With per-layer barriers removed (VK-1385) a worker would otherwise run this.
        // After PostUpdate, so it reads this frame's camera.
        frameTaskGraph->addTask("AudioListener", services::RegistryAccess::Shared, [this]() {
            if (audioSceneUpdater) {
                const float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                // VK-1506: listener (camera) velocity feeds doppler.
                audioSceneUpdater->updateListenerFromPrimaryCamera(dt);
            }
        }, threading::JobPriority::NORMAL, /*mainThread=*/true);

        // Structural: weather state, zone enter/exit and lightning notifications call script callbacks inline
        // (ScriptWeatherEventBridge).
        frameTaskGraph->addTask("Weather", services::RegistryAccess::Structural, [this]() {
            float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
            events::weather::UpdateWeatherCommand cmd;
            cmd.deltaTime = dt;
            events::EventDispatcher::instance().execute(cmd);
        });

        // VK-1566: advance the day-night cycle + rotate the sun entity BEFORE the Transforms
        // bake so the sky, sun color, and shadows read the same fresh angles.
        frameTaskGraph->addTask("SunSync", services::RegistryAccess::Shared, [this]() {
            float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
            events::atmosphere::UpdateDayNightCommand cmd;
            cmd.deltaTime = dt;
            events::EventDispatcher::instance().execute(cmd);
        });

        frameTaskGraph->addTask("Ocean", services::RegistryAccess::Shared, [this]() {
            float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
            events::ocean::UpdateOceanCommand cmd;
            cmd.deltaTime = dt;
            events::EventDispatcher::instance().execute(cmd);
        });

        // VK-1823: Structural (plugin code cannot be audited). After Volumetric: it never overlaps the gameplay
        // chain, and plugins see this frame's movement.
        frameTaskGraph->addTask("Plugins", services::RegistryAccess::Structural, [this]() {
            if (pluginManager) {
                // VK-992: plugin update delta defaults to scaled gameplay time.
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                pluginManager->updateAll(dt);
            }
        });

        // VK-1828 (mirrors the editor's VK-1822 task): Structural (creates and deletes fragment entities, adds and
        // removes Jolt bodies). After Plugins, so every trigger of this frame (contacts, Scripts, BehaviorTrees,
        // Plugins) has queued its fragments and VFX and Transforms see them this frame. Guarded: a frame task must
        // never throw.
        frameTaskGraph->addTask("Destruction", services::RegistryAccess::Structural, [this]() {
            if (engineTime::Timer::isGameTimeActive() && destructionService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                try { destructionService->update(dt); }
                catch (const std::exception& e) { vfLogError("[Destruction] update threw: {}", e.what()); }
            }
        });

        // Dependencies
        // Weather runs after the input callbacks and before physics (it calls scripts, so it is on the chain).
        frameTaskGraph->addDependency("Weather", "Input");
        frameTaskGraph->addDependency("PhysicsKick", "Input");
        frameTaskGraph->addDependency("PhysicsKick", "Weather");
        // SunSync and Ocean overlap each other and the Jolt step job, never a Structural task. Ocean is no longer a
        // leaf that could run beside PostUpdate and the render thread.
        frameTaskGraph->addDependency("SunSync", "Weather");
        frameTaskGraph->addDependency("SunSync", "PhysicsKick");
        frameTaskGraph->addDependency("Ocean", "Weather");
        frameTaskGraph->addDependency("Ocean", "PhysicsKick");
        frameTaskGraph->addDependency("PhysicsSync", "PhysicsKick");
        frameTaskGraph->addDependency("PhysicsSync", "SunSync");
        frameTaskGraph->addDependency("PhysicsSync", "Ocean");
        frameTaskGraph->addDependency("Scripts", "PhysicsSync");
        frameTaskGraph->addDependency("VFX", "Scripts");
        // VK-1657: Weather drives the precipitation instance the VFX tick advances; Plugins and Destruction
        // write EnTT / spawn effects the VFX task reads.
        frameTaskGraph->addDependency("VFX", "Weather");
        frameTaskGraph->addDependency("VFX", "Plugins");
        frameTaskGraph->addDependency("Controllers", "Scripts");
        frameTaskGraph->addDependency("BehaviorTrees", "Controllers");
        frameTaskGraph->addDependency("Navmesh", "BehaviorTrees");
        frameTaskGraph->addDependency("Volumetric", "Navmesh");
        frameTaskGraph->addDependency("EQS", "Controllers");
        frameTaskGraph->addDependency("BehaviorTrees", "EQS");
        // VK-1823 / VK-1828: Plugins, then Destruction, at the end of the gameplay chain.
        frameTaskGraph->addDependency("Plugins", "Volumetric");
        frameTaskGraph->addDependency("Destruction", "Plugins");
        frameTaskGraph->addDependency("VFX", "Destruction");

        // === Full frame pipeline tasks ===

        auto sceneGraphFn = bootstrap->getSceneGraphUpdateFn();
        // Structural: SceneGraphSystem::updateWorldTransforms emplaces a WorldTransformComponent on every entity
        // that lacks one.
        frameTaskGraph->addTask("Transforms", services::RegistryAccess::Structural, [sceneGraphFn]() {
            if (sceneGraphFn) sceneGraphFn();
        });

        // VK-1505: emitter following is independent of the listener and must read
        // WorldTransformComponents produced by Transforms, so it is its own task ordered
        // after them (mirrors the editor's AudioEmitters task). Pinned to the main thread
        // for the same reason as AudioListener above, and additionally because occlusion
        // fires a synchronous physics RaycastQuery (AudioSceneUpdater::serveOcclusionRays).
        frameTaskGraph->addTask("AudioEmitters", services::RegistryAccess::Shared, [this]() {
            if (audioSceneUpdater) {
                audioSceneUpdater->updateEmitters(
                    static_cast<float>(engineTime::Timer::getGameDeltaTime()));
            }
        }, threading::JobPriority::NORMAL, /*mainThread=*/true);

        // Pinned to the main thread: prepares cameras and dispatches render commands
        // (offScreen->prepareCameras, UpdateMeshCamera/IBL, prepareViewport) - the
        // runtime equivalent of the editor's main-thread ViewPort camera prep. With
        // per-layer barriers removed (VK-1385) this would otherwise run on a worker.
        // Structural: it runs the late scripts.
        frameTaskGraph->addTask("PostUpdate", services::RegistryAccess::Structural, [this]() {
            // Late scripts (VK-992: scaled gameplay delta, paused on freeze — mirrors editor)
            if (engineTime::Timer::isGameTimeActive() && scriptingService) {
                float dt = static_cast<float>(engineTime::Timer::getGameDeltaTime());
                try { scriptingService->lateUpdateScripts(dt); }
                catch (const std::exception& e) { vfLogError("[Script] lateUpdateScripts threw: {}", e.what()); }
            }

            // Camera preparation
            if (auto* offScreen = bootstrap->getOffScreenProvider()) {
                offScreen->prepareCameras();
            }

            // Push primary camera matrices
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = scene::findGameCamera(registry);
            if (entity != entt::null && registry.all_of<components::WorldTransformComponent>(entity)) {
                auto& camComp = registry.get<components::CameraComponent>(entity);
                auto& worldTransform = registry.get<components::WorldTransformComponent>(entity);

                // VK-1416: when a script owns the camera matrices (viewMatrixOverride), skip the
                // engine recompute and use the stored view/projection as-is.
                glm::vec3 cameraPos;
                if (!camComp.viewMatrixOverride) {
                    if (windowStateService) {
                        uint32_t w = windowStateService->getWidth();
                        uint32_t h = windowStateService->getHeight();
                        if (w > 0 && h > 0) {
                            float newAspect = static_cast<float>(w) / static_cast<float>(h);
                            if (std::abs(camComp.aspectRatio - newAspect) > 0.001f) {
                                camComp.aspectRatio = newAspect;
                                camComp.updateProjectionMatrix();
                            }
                        }
                    }

                    // World-space eye position with the camera's LOCAL Euler rotation. Decomposing the
                    // world matrix to Euler (extractEulerAngleXYZ) has its gimbal singularity on the middle
                    // (yaw) axis at ±90°, which flips a yawing fixed-pitch camera to the sky (VK-1350).
                    const auto& localTransform = registry.get<components::TransformComponent>(entity);
                    camComp.updateViewMatrixFromWorldEye(worldTransform.worldMatrix, localTransform);
                    cameraPos = glm::vec3(worldTransform.worldMatrix[3]);
                } else {
                    cameraPos = glm::vec3(glm::inverse(camComp.viewMatrix)[3]);
                }

                events::render::UpdateMeshCameraCommand meshCameraCmd;
                meshCameraCmd.viewMatrix = camComp.viewMatrix;
                meshCameraCmd.projectionMatrix = camComp.projectionMatrix;
                meshCameraCmd.cameraPosition = cameraPos;
                // VK-992: gameplay shader time (VFX uv-scroll via cameraUBO.time, ocean
                // wave-evolution via the shared currentTime) slows with timeScale. The
                // same clock as the editor's camera and the billboard natives (VK-1904).
                meshCameraCmd.time = static_cast<float>(engineTime::Timer::getShaderTime());
                events::EventDispatcher::instance().execute(meshCameraCmd);

                events::render::CameraPositionUpdatedNotification camPosNotif;
                camPosNotif.position = cameraPos;
                events::EventDispatcher::instance().publish(camPosNotif);

                events::render::UpdateIBLCameraCommand iblCameraCmd;
                iblCameraCmd.viewMatrix = camComp.viewMatrix;
                iblCameraCmd.projectionMatrix = camComp.projectionMatrix;
                events::EventDispatcher::instance().execute(iblCameraCmd);
            }

            // VK-1673: CPU-side preparation only; the render thread renders it after the handoff below.
            if (runtimeRenderService) {
                runtimeRenderService->prepareViewport();
            }
        }, threading::JobPriority::NORMAL, /*mainThread=*/true);

        // The render handoff: FrameSynchronizer::endFrame() wakes the render thread. Nothing may depend on it.
        auto renderFn = bootstrap->getRenderFn();
        frameTaskGraph->addRenderHandoff("Render", [renderFn]() {
            if (renderFn) renderFn();
        });

        // Transforms depend on all service updates completing
        frameTaskGraph->addDependency("Transforms", "SunSync");
        frameTaskGraph->addDependency("Transforms", "BehaviorTrees");
        frameTaskGraph->addDependency("Transforms", "Navmesh");
        frameTaskGraph->addDependency("Transforms", "Volumetric");
        frameTaskGraph->addDependency("Transforms", "Plugins");
        frameTaskGraph->addDependency("Transforms", "VFX");
        frameTaskGraph->addDependency("Transforms", "Destruction");

        // PostUpdate after transforms.
        frameTaskGraph->addDependency("PostUpdate", "Transforms");

        // The listener reads the camera PostUpdate prepared this frame (it used to run before Transforms, on the
        // previous frame's camera, beside the gameplay chain).
        frameTaskGraph->addDependency("AudioListener", "PostUpdate");

        // VK-1505: emitters must read up-to-date WorldTransformComponents.
        frameTaskGraph->addDependency("AudioEmitters", "Transforms");
        // VK-1518: occlusion rays fire from occlusionListenerPosition, which
        // updateListenerFromPrimaryCamera -> updateReverbZones writes. A direct edge: it states a real data
        // dependency, and an edge naming an unknown task now refuses to compile instead of vanishing.
        frameTaskGraph->addDependency("AudioEmitters", "AudioListener");

        // Render after PostUpdate, and after the audio tasks: they touch the registry, and nothing may run beside
        // the render thread once it is awake.
        frameTaskGraph->addDependency("Render", "PostUpdate");
        frameTaskGraph->addDependency("Render", "AudioEmitters");

        if (!frameTaskGraph->compile()) {
            throw std::logic_error("[FrameTaskGraph] The runtime frame task graph refused to compile "
                "(see the [FrameTaskGraph] errors above)");
        }
        frameTaskGraph->registerEventHandlers();
    }

}
