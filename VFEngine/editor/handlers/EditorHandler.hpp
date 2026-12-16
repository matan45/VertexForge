#pragma once
#include <memory>
#include <string>
#include <atomic>
#include <functional>
#include "WindowImguiHandler.hpp"
#include "../mcp/EditorMcpHost.hpp"
#include "events/EventDispatcher.hpp"
#include "impl/project/ProjectServiceImpl.hpp"

#include "interfaces/project/ISceneService.hpp"
#include "interfaces/render/IEditorRenderService.hpp"
#include "interfaces/input/IInputService.hpp"
#include "interfaces/input/IActionMappingService.hpp"
#include "interfaces/editor/IWindowStateService.hpp"
#include "interfaces/render/IPreviewService.hpp"
#include "interfaces/editor/IEditorModeService.hpp"
#include "interfaces/audio/IAudioService.hpp"
#include "interfaces/scripting/IScriptingService.hpp"
#include "interfaces/editor/IUndoRedoService.hpp"
#include "interfaces/project/IFileOperationsService.hpp"
#include "interfaces/physics/IPhysicsService.hpp"
#include "interfaces/navmesh/INavmeshService.hpp"
#include "interfaces/project/IProjectService.hpp"
#include "interfaces/terrain/ITerrainService.hpp"
#include "interfaces/terrain/IOceanService.hpp"
#include "interfaces/editor/ISculptModeService.hpp"
#include "interfaces/terrain/IBrushService.hpp"
#include "interfaces/terrain/IPaintModeService.hpp"
#include "interfaces/terrain/IPaintBrushService.hpp"
#include "interfaces/terrain/IHoleModeService.hpp"
#include "interfaces/terrain/IHoleBrushService.hpp"
#include "interfaces/terrain/ICaveModeService.hpp"
#include "interfaces/terrain/ICaveBrushService.hpp"
#include "interfaces/terrain/ITerrainRaycastService.hpp"
#include "interfaces/terrain/ISplineTerrainService.hpp"
#include "interfaces/vegetation/IGrassService.hpp"
#include "interfaces/vegetation/IVegetationBrushService.hpp"
#include "interfaces/vegetation/IVegetationBrushModeService.hpp"
#include "interfaces/meshbrush/IMeshBrushService.hpp"
#include "interfaces/meshbrush/IMeshBrushModeService.hpp"
#include "interfaces/foliage/IFoliageBrushService.hpp"
#include "interfaces/foliage/IFoliageBrushModeService.hpp"
#include "interfaces/physics/IPhysicsAnimationService.hpp"
#include "interfaces/render/IRenderTextureService.hpp"
#include "interfaces/physics/IControllerService.hpp"
#include "interfaces/render/IRenderHookService.hpp"
#include "interfaces/render/ICustomPipelineService.hpp"
#include "interfaces/render/IPostProcessEffectService.hpp"
#include "interfaces/render/IPluginTextureService.hpp"
#include "interfaces/render/IDebugDrawService.hpp"
#include "interfaces/render/IBillboardRenderService.hpp"
#include "interfaces/render/IDecalRenderService.hpp"
#include "interfaces/render/ILightStreamingService.hpp"
#include "interfaces/render/IObjectStreamingService.hpp"
#include "interfaces/render/IGIService.hpp"
#include "interfaces/ai/IBehaviorTreeService.hpp"
#include "interfaces/ai/IEQSService.hpp"
#include "interfaces/volumetric/IVolumetricNavService.hpp"
#include "interfaces/input/IRuntimePickerService.hpp"
#include "interfaces/weather/IWeatherService.hpp"
#include "interfaces/destruction/IDestructionService.hpp"
#include "impl/components/IKComponentService.hpp"
#include "interfaces/lifecycle/IAssetLifecycleService.hpp"
#include "interfaces/asset/IAssetDatabaseService.hpp"
#include "interfaces/world/IWorldSectorService.hpp"
#include "interfaces/memory/ICpuMemoryService.hpp"
#include "events/EventTypes.hpp"

namespace services {
	class FrameTaskGraph;
}

namespace plugin {
	class PluginManager;
}

namespace core {
	class EditorBootstrap;
}

namespace core::audio {
	class AudioSceneUpdater;
}

namespace services {
	class PhysicsPlayModeHandler;
	class VFXPlayModeHandler;
	class VFXRuntimeServiceImpl;
	class VFXSequencePlayModeHandler;
	class VFXSequenceRuntimeServiceImpl;
	class VFXEditPreviewHandler;
	class VFXAssetSummaryService;
	class RenderTexturePlayModeHandler;
	class BehaviorTreePlayModeHandler;
	class BehaviorTreeAuthoringService;
	class EQSAuthoringService;
	class EditorRenderServiceImpl;
	class SaveService;
	class ConfigService;
	class EditorSettingsService;
	class EditorKeybindingServiceImpl;
}

namespace handlers {
	class ExportHandler;
	class HeightmapGenerationHandler;
	class PluginComponentHandler;
	class PluginMcpToolHandler;
	class PluginPostProcessEffectHandler;
}

namespace handlers {

	class EditorHandler
	{
	public:
		// VK-1682: what EditorHandler::loadProject did.
		struct ProjectLoadResult
		{
			bool loaded = false;       // the .vfproj is the open project now
			bool sceneQueued = false;  // its startup scene load was queued; it runs in the first frame
			std::string warning;       // UTF-8: why the startup scene was not queued; empty otherwise
		};

		// VK-1682: how the startup finished, once the queued scene load is no longer pending.
		struct StartupOutcome
		{
			bool sceneLoaded = false;  // a scene finished loading while the watch was armed
			std::string message;       // UTF-8, for the launch status file
		};
		using StartupCallback = std::function<void(const StartupOutcome&)>;

	private:
		struct StartupWatch;

		std::unique_ptr<core::EditorBootstrap> bootstrap;

		std::unique_ptr<WindowImguiHandler> windowImguiHandler;
		
		std::shared_ptr<services::ISceneService> sceneService;
		std::shared_ptr<services::IEditorRenderService> renderService;
		services::EditorRenderServiceImpl* editorRenderServiceImpl = nullptr;
		std::shared_ptr<services::IInputService> inputService;
		std::shared_ptr<services::IActionMappingService> actionMappingService;
		std::shared_ptr<services::IWindowStateService> windowStateService;
		std::shared_ptr<services::IPreviewService> previewService;
		std::shared_ptr<services::IEditorModeService> editorModeService;
		std::shared_ptr<services::IAudioService> audioService;
		std::shared_ptr<services::IScriptingService> scriptingService;
		std::shared_ptr<services::IUndoRedoService> undoRedoService;
		std::shared_ptr<services::IFileOperationsService> fileOperationsService;
		std::shared_ptr<services::IPhysicsService> physicsService;
		std::shared_ptr<services::IProjectService> projectService;
		std::shared_ptr<services::ITerrainService> terrainService;
		std::shared_ptr<services::IOceanService> oceanService;
		std::shared_ptr<services::ISculptModeService> sculptModeService;
		std::shared_ptr<services::IBrushService> brushService;
		std::shared_ptr<services::IPaintModeService> paintModeService;
		std::shared_ptr<services::IPaintBrushService> paintBrushService;
		std::shared_ptr<services::IHoleModeService> holeModeService;
		std::shared_ptr<services::IHoleBrushService> holeBrushService;
		std::shared_ptr<services::ICaveModeService> caveModeService;
		std::shared_ptr<services::ICaveBrushService> caveBrushService;
		std::shared_ptr<services::ITerrainRaycastService> terrainRaycastService;
		std::shared_ptr<services::ISplineTerrainService> splineTerrainService;
		std::shared_ptr<services::IPhysicsAnimationService> physicsAnimationService;
		std::shared_ptr<services::INavmeshService> navmeshService;
		std::shared_ptr<services::IVolumetricNavService> volumetricNavService; // VK-1660
		std::unique_ptr<core::audio::AudioSceneUpdater> audioSceneUpdater;
		// VK-1505: editor reverb-zone tracking. Declared AFTER audioSceneUpdater so it is
		// destroyed FIRST (unsubscribes before the updater it captures is torn down).
		events::ScopedSubscription reverbCameraSubscription;
		// VK-1506: caches the doppler teleport-guard speed from applied audio settings.
		// Same destruction-order rule (after audioSceneUpdater).
		events::ScopedSubscription audioSettingsSubscription;
		std::unique_ptr<services::PhysicsPlayModeHandler> physicsPlayModeHandler;
		std::unique_ptr<services::VFXPlayModeHandler> vfxPlayModeHandler;
		std::unique_ptr<services::VFXRuntimeServiceImpl> vfxRuntimeService;
		std::unique_ptr<services::VFXSequencePlayModeHandler> vfxSequencePlayModeHandler;
		std::unique_ptr<services::VFXSequenceRuntimeServiceImpl> vfxSequenceRuntimeService;
		std::unique_ptr<services::VFXEditPreviewHandler> vfxEditPreviewHandler;   // VK-1657: MCP vfx_play / vfx_stop
		std::unique_ptr<services::VFXAssetSummaryService> vfxAssetSummaryService; // VK-1657: MCP effect / combo summaries
		std::shared_ptr<services::IRenderTextureService> renderTextureService;
		std::unique_ptr<services::RenderTexturePlayModeHandler> renderTexturePlayModeHandler;
		std::shared_ptr<services::IControllerService> controllerService;
		std::shared_ptr<services::IKComponentService> ikComponentService;
		std::shared_ptr<services::IRenderHookService> renderHookService;
		std::shared_ptr<services::ICustomPipelineService> customPipelineService;
		std::shared_ptr<services::IPostProcessEffectService> postProcessEffectService;
		std::shared_ptr<services::IPluginTextureService> pluginTextureService;
		std::shared_ptr<services::IDebugDrawService> debugDrawService;
		std::shared_ptr<services::IAssetLifecycleService> assetLifecycleService;
		std::shared_ptr<services::ICpuMemoryService> cpuMemoryService;
		std::shared_ptr<services::IAssetDatabaseService> assetDatabaseService;
		std::shared_ptr<services::IWorldSectorService> worldSectorService;
		std::shared_ptr<services::IGrassService> grassService;
		std::shared_ptr<services::IVegetationBrushService> vegetationBrushService;
		std::shared_ptr<services::IVegetationBrushModeService> vegetationBrushModeService;
		std::shared_ptr<services::IMeshBrushService> meshBrushService;
		std::shared_ptr<services::IMeshBrushModeService> meshBrushModeService;
		std::shared_ptr<services::IFoliageBrushService> foliageBrushService;
		std::shared_ptr<services::IFoliageBrushModeService> foliageBrushModeService;
		std::shared_ptr<services::IBillboardRenderService> billboardRenderService;
		std::shared_ptr<services::IDecalRenderService> decalRenderService;
		std::shared_ptr<services::ILightStreamingService> lightStreamingService;
		std::shared_ptr<services::IObjectStreamingService> objectStreamingService;
		std::shared_ptr<services::IGIService> giService;
		std::shared_ptr<services::IBehaviorTreeService> behaviorTreeService;
		std::unique_ptr<services::BehaviorTreePlayModeHandler> behaviorTreePlayModeHandler;
		std::unique_ptr<services::BehaviorTreeAuthoringService> behaviorTreeAuthoringService; // VK-1660: MCP bt_* asset load/save
		// VK-1660: reset AFTER behaviorTreeService - stopping trees dispatches CancelEQSQueryCommand.
		std::shared_ptr<services::IEQSService> eqsService;
		std::unique_ptr<services::EQSAuthoringService> eqsAuthoringService; // VK-1660: MCP eqs_* template load/save
		std::shared_ptr<services::IRuntimePickerService> runtimePickerService;
		std::shared_ptr<services::IWeatherService> weatherService;
		std::shared_ptr<services::IDestructionService> destructionService;

		std::unique_ptr<handlers::ExportHandler> exportHandler;
		std::unique_ptr<handlers::HeightmapGenerationHandler> heightmapGenerationHandler; // VK-1653: MCP heightmap jobs
		std::unique_ptr<handlers::PluginComponentHandler> pluginComponentHandler;
		std::unique_ptr<handlers::PluginMcpToolHandler> pluginMcpToolHandler;
		std::unique_ptr<handlers::PluginPostProcessEffectHandler> pluginPostProcessEffectHandler; // VK-1655: MCP plugin effect list/toggle

		std::unique_ptr<services::SaveService> saveService;
		std::unique_ptr<services::ConfigService> configService;
		std::unique_ptr<services::EditorSettingsService> editorSettingsService;
		std::shared_ptr<services::EditorKeybindingServiceImpl> editorKeybindingService;

		std::unique_ptr<plugin::PluginManager> pluginManager;

		std::unique_ptr<services::FrameTaskGraph> frameTaskGraph;

		events::SubscriptionToken resizeSubscription;
		events::SubscriptionToken displaySettingsSubscription;

		// Set by the fixedUpdateScripts callback when fixedUpdateScripts itself throws. An
		// error a script throws in onFixedUpdate never gets that far (VK-1835: it is reported
		// per script inside), so this is a failure outside the hooks, e.g. in a coroutine the
		// fixed-update tick resumes, or in the registry. The callback can run on a worker
		// thread (the PhysicsSync task is not pinned to the main thread), so we cannot
		// dispatch a mode change from inside it; instead we flag here and the frame callback
		// applies the Stop at the top of the next frame, on the main thread, with no task in
		// flight and the render thread idle. True SEH/JIT faults are not catchable here and
		// still route to the crash handler.
		std::atomic<bool> playFatalErrorRequested{false};

		// VK-1834: set by the RequestAppQuitCommand handler when a script calls App::quit(code) (the native runs on a
		// frame-task worker). The frame callback stops Play mode at the top of the next frame; the editor never exits,
		// the code is only logged.
		std::atomic<bool> appQuitRequested{false};
		std::atomic<int> appQuitExitCode{0};

		// VK-1682: handed to the ProjectServiceImpl in initializeServices(); moves the editor lock.
		services::ProjectServiceImpl::OpenGuard projectOpenGuard;
		// VK-1682: armed by watchStartup(), polled after each frame's task graph, then cleared.
		std::unique_ptr<StartupWatch> startupWatch;

		// VK-1650: MCP server for AI agent control. Declared LAST so it is destroyed
		// first; cleanUp() also shuts it down before any service it dispatches to.
		editor::McpLaunchOptions mcpLaunchOptions;
		std::unique_ptr<editor::EditorMcpHost> mcpHost;

	public:
		explicit EditorHandler();
		~EditorHandler();

		void init();
		void run() const;
		void cleanUp();

		// Loads the project and queues its startup scene (the load itself runs in the first frame).
		ProjectLoadResult loadProject(const std::string& projectPath);

		// VK-1682: calls `onDone` on the main thread after the first frame in which no scene load is
		// pending, i.e. once the startup scene queued by loadProject has loaded, failed or was never
		// queued. `warning` is loadProject's warning. The splash is closed first.
		void watchStartup(std::string warning, StartupCallback onDone);

		// Command-line MCP flags (--mcp, --mcp-port, --mcp-token). Call before init().
		void setMcpLaunchOptions(const editor::McpLaunchOptions& options) { mcpLaunchOptions = options; }

		// VK-1682: asked before any project becomes the open one (see ProjectServiceImpl). Call before init().
		void setProjectOpenGuard(services::ProjectServiceImpl::OpenGuard guard) { projectOpenGuard = std::move(guard); }

	private:
		void pollStartupWatch();
		void initializeServices();
		void createCoreServices();
		void createMediaServices();
		void createPhysicsServices();
		void createVFXServices();
		void createTerrainServices();
		void createOceanServices();
		void createVegetationServices();
		void createMeshBrushServices();
		void createFoliageBrushServices();
		void createAIServices();
		void createWeatherServices();
		void registerAllEventHandlers();
		void setupEventSubscriptions();
		void cleanupEventSubscriptions();
		void buildFrameTaskGraph();
	};
}
