#pragma once
#include <cstdint>

namespace plugin {

    // Increment this when the plugin API changes in an incompatible way.
    // Plugins built against a different version will be rejected at load time.
    // v10: script Value access (scriptArray*/scriptObject*/scriptMake*) on PluginContext.
    // v11: onActivate/onDeactivate lifecycle hooks on IPlugin (per-scene soft-disable).
    // v12: registerAssetImporter on PluginContext (full custom asset importers).
    // v13: registerPostProcessEffect on PluginContext (scene-color read-modify-write
    //      full-screen post-process effects: tone mapping, grading, LUT, sharpen).
    // v14: setFieldAttributes on PluginContext + FieldAttributes/Field (per-field
    //      inspector metadata: label, tooltip, group, units, range/slider, color,
    //      multiline, read-only/hidden, asset-filter) for native plugin components.
    // v15: registerAssetType/unregisterAssetType on PluginContext +
    //      PluginAssetTypeDesc/PluginAssetTypeHandle — plugins declare custom
    //      asset types (extension, Content Browser metadata, Create entry,
    //      dependency scanning, export) without editing engine asset tables.
    //      Also resolveAssetPath(guidHex) + resolveProjectPath(relPath) so
    //      plugins can load assets dragged into their AssetRef component fields
    //      and assets they reference by project-relative path at runtime.
    // v16: findAssetPathsByExtension on PluginContext so plugins can build
    //      read-only indexes over project assets without guessing project roots.
    // v17: registerUITexture/unregisterUITexture on PluginContext — expose a plugin
    //      2D texture as a generic UI image source (bind any plugin/GPU texture to a
    //      UIImageComponent by key; used for a smooth minimap fog-of-war overlay).
    // v18: VFXPreviewParams appends loopDuration for finite-burst loop previews.
    // v19: services::AudioParams appends priority (voice-budget arbitration weight;
    //      lower = more important). It crosses the boundary by reference in
    //      PluginContext::playSound3D/playStreamingSound, so a plugin built against v18
    //      would construct a shorter object and the engine would read past its end.
    // v20: services::AudioParams appends fadeInMs (ramp a sound up from silence instead of
    //      starting at full gain; 0 = no fade). Same boundary and same hazard as v19 — it
    //      crosses by reference in PluginContext::playSound3D/playStreamingSound, so a plugin
    //      built against v19 would construct a shorter object and the engine would read past
    //      its end.
    // v21: VK-1513's priority is REMOVED from components::AudioSource2DComponent and
    //      services::AudioSource2DData. 2D sources play through the streaming path, which
    //      allocates its own AL sources and is never voice-budgeted, so the field could
    //      never do anything. A removal is as breaking as an append: both types are
    //      SDK-exported and embedded by value, so a plugin built against v20 would lay the
    //      trailing fields out at the wrong offsets. services::AudioParams::priority is
    //      untouched — it still arbitrates the pooled 3D path.
    // v22: registerMcpTool/unregisterMcpTool on PluginContext + PluginMcpToolDesc/
    //      PluginMcpToolResult (VK-1652) — plugins contribute tools to the Editor's MCP
    //      server. The two virtuals are inserted after registerEditorWindow, so every
    //      later vtable slot shifts: every plugin must rebuild.
    // v23: VK-1657 per-entity VFX parameters. components::VFXComponent and
    //      services::VFXData gain `overrides` (vector of vfx::VFXParamOverride);
    //      services::VFXEmitterOverrides appends blendMode / sortOrder / colorTint and
    //      services::VFXRuntimeParams appends `persistent`. VFXRuntimeParams crosses the
    //      boundary by reference in PluginContext::createVFXInstance and the other types
    //      are SDK-exported and embedded by value, so a plugin built against v22 would lay
    //      them out at the wrong size. IVFXRuntimeProvider also appends a virtual.
    // v24: VK-1660 AI tools. SDK-exported layouts change: components::BehaviorTreeComponent gains
    //      `initialValues`, components::NavmeshAgentComponent gains `baseOffset`, the volumetric
    //      navigation components are redesigned, and the EQS types (EQSCandidate, EQSContext,
    //      EQSProviderRefs, EQSTestConfig) change. Interfaces change: IBTTaskExecutor (executeMoveTo,
    //      new executeFollowRoute), IBehaviorTreeProvider and INavmeshProvider append virtuals, and
    //      IEQSProvider / IVolumetricNavProvider are rewritten. BTNodeType, ComponentTypeId and
    //      AssetType append values. No in-tree plugin uses these types, but every plugin rebuilds.
    // v25: VK-1661 FXAA. postprocess::PostProcessSettings appends `fxaa` (FXAASettings) and
    //      postprocess::EffectType gains FXAA before PluginCustom. PostProcessSettings is SDK-exported and
    //      crosses the boundary by value through the dispatcher plugins reach with
    //      PluginContext::getEventDispatcher() (ApplyPostProcessSettingsCommand, GetPostProcessSettingsQuery,
    //      and RenderSettings::postProcess in Get/SetRenderSettings), so a plugin built against v24 would lay it
    //      out at the wrong size. No in-tree plugin uses these types, but every plugin rebuilds.
    // VK-1680 (no bump): Config.hpp's `Version` now comes from the repo-root VERSION file (generated
    //      EngineVersion.generated.hpp) and binary assets carry the new AssetFormatVersion. FileVersion
    //      keeps its 12-byte layout. Importers (e.g. PSDImport) must stamp AssetFormatVersion, never
    //      Version, or their files are rejected after the next VERSION bump.
    // VK-1687 (no bump): config::ProjectConfig is unchanged (GetCurrentProjectQuery still reports the
    //      resolved workingDirectory); ProjectServiceImpl keeps the authored value in private members.
    //      New types only: events::scene::QueueStartupSceneCommand / StartupSceneResult.
    // VK-1690 (no bump): config::ProjectConfig is unchanged. New: ProjectSerialization::stampEngineVersions
    //      (ProjectStamp / ProjectStampStatus), AssetFormatVersion::toString() and a private ProjectServiceImpl
    //      member; saveProject also writes the .vfproj assetFormatVersion.
    // v26: VK-1726 per-user game state. config::ProjectConfig gains `publisher` and `stateLocation`
    //      (it crosses the boundary by value through GetCurrentProjectQuery / UpdateProjectConfigCommand),
    //      ExportSettings (EditorPreferences, GetEditorSettingsQuery) gains `portableBuild`, and
    //      ExportGameCommand gains `portableBuild`. Every plugin rebuilds.
    // VK-1804 (no bump): new types only (postprocess::WeatherPostProcessState,
    //      events::postprocess::ApplyWeatherPostProcessCommand) and one virtual appended to
    //      services::IPostProcessProvider, which a plugin can neither obtain nor implement (PluginContext
    //      exposes only the dispatcher). No SDK-exported layout changes: postprocess::PostProcessSettings
    //      and the other post-process events are untouched.
    // v27: VK-1836 the dead streaming-init budget is removed. types::AnimationLODSettings loses
    //      `maxStreamingInitPerFrame` (RenderSettings crosses the boundary by value through
    //      Get/SetRenderSettings), the animation budget events (AnimationBudgetStatsResult,
    //      AnimationLODConfigResult, SetAnimationLODConfigCommand) and IAnimatorProvider::BudgetStats /
    //      LODConfig lose their streaming-init fields. A removal is as breaking as an append. No in-tree
    //      plugin uses them, but every plugin rebuilds.
    // v28: VK-1873 components::FragmentComponent gains `spawnScale` (SDK-exported and reachable through
    //      PluginContext::getRegistry(), so a plugin built against v27 would lay it out at the wrong size).
    //      VK-1881 services::IPhysicsProvider loses its unused ragdoll and kinematic virtuals, and
    //      createPhysicsAnimation its position and rotation parameters, which shifts
    //      its later vtable slots. No in-tree plugin uses them, but every plugin rebuilds.
    //      VK-1894 services::IAnimatorProvider gains getPlayback, which shifts its later vtable slots, and
    //      behaviortree::IBTTaskExecutor replaces executePlayAnimation with getAnimationPlayback and
    //      startAnimationState.
    // VK-1855 (no bump): PluginContext::managedSubscribe keeps its signature; it now ignores subscribeEvent
    //      tokens, whose ids have the top bit set.
    // v29: one bump for the VK-1899..1906 batch. VK-1899 world::SectorStreamingConfig loses
    //      `enableGPUObjectStreaming` (SDK-exported, and CreateWorldCommand carries it by value). The object
    //      streaming that never ran is gone: events::render::objectstreaming is now events::render::hlodmesh with
    //      only the two HLOD mesh commands, and IObjectStreamingProvider / IObjectStreamingService are now
    //      IHLODMeshProvider / IHLODMeshService. IRenderTextureProvider gains showLatestImages, which shifts its
    //      later vtable slots. No in-tree plugin uses them, but every plugin rebuilds.
    // VK-1816 (no bump): new types only (services::TerrainDrawHealth, events::render::GetTerrainDrawHealthQuery,
    //      events::render::lightstreaming::IsLightStreamingRunningQuery), one virtual appended to
    //      services::IOffScreenProvider and two to services::ILightStreamingProvider, which a plugin can neither
    //      obtain nor implement (PluginContext exposes only the dispatcher). No SDK-exported layout changes:
    //      the draw canary is not a field of TerrainDebugStats for that reason.
    // VK-1817 (no bump): threading::TaskProfiler, render::GpuPassStats, resource::AssetLifecycleManager,
    //      resource::ResourceLoadScheduler and services::FrameTaskGraph gain members (some private layouts
    //      change), and forceRelease() returns bool. All are singletons or host-owned objects that a plugin never
    //      creates, copies or embeds; no virtual function and no event struct changes.
    // VK-1818 (no bump): new types only (services::VFXInstanceRow, vfxruntime::GetVFXInstancesQuery,
    //      events::audio::VoiceCaptureState and its query and command, events::navmesh::NavigationDebugData and
    //      its query, events::world::StreamingRing and its query, types::voicerows, services::rttdebug) and one
    //      virtual with a default body appended to services::IVFXRuntimeProvider, which a plugin can neither
    //      obtain nor implement. No existing exported struct changes.
    // VK-1819 (no bump): new types only (events::editor::SetSessionLogLevelCommand / GetLogLevelStateQuery,
    //      events::application::GetMainWindowStateQuery / SetMainWindowCommand, events::render's validation events
    //      and their data). util::minLogLevel is now a std::atomic, but it is a per-binary inline variable;
    //      launch::EditorArguments gains `streamlineLog`, and no plugin is ever handed one.
    // VK-1821 (no bump): new types only (postprocess::UpscaleSupport and its parts,
    //      events::postprocess::GetUpscaleSupportQuery, which only the editor answers).
    //      services::UpscaleStatus and services::IPostProcessProvider are unchanged.
    // VK-1844 (no bump): new types only (events::destruction::GetDestructionStateQuery,
    //      services::DestructionStateData and its parts). DestructionServiceImpl, DebrisManager and
    //      DamagePropagationManager gain private members and non-virtual accessors; they are SDK-exported, but a
    //      plugin cannot obtain one (PluginContext exposes only the dispatcher). The command and notification
    //      structs keep their layout. DestructibleComponentData::fragmentLifetime defaults to 10, as the component
    //      does (was 5); no plugin of the repo creates one.
    // VK-1845 / VK-1818 (no bump): new types only (events/world/WorldInspectionEvents.hpp, data/WorldInspectionData.hpp,
    //      StreamingRing and GetStreamingRingQuery in WorldSectorEvents.hpp). No event or DTO a plugin could already use
    //      changed. SectorStreamer::update got two defaulted parameters, SectorEntityLoader's
    //      EntityAlreadyAliveCallback a 4th one and the loader a new EntityLoadFailedCallback: engine internals of
    //      World.dll, which no plugin links.
    // v30: one bump for the VK-1922..1945 batch. Every plugin rebuilds.
    //      New for plugins: PluginContext::writeFileAtomically (VK-1938, a new last virtual) replaces a file whole or
    //      leaves the old one and says why; use it instead of std::ofstream. saveConfig does the same now, and keeps a config
    //      that loadConfig could not read as config.unreadable.json.
    //      pipeline::ImportContext gains writeOutput: an AssetImporter writes its assets with it, and they are swapped
    //      in together at the end of the source file.
    //      Behaviour: a render texture lives only while a RenderTextureComponent names its id (VK-1924), so a plugin
    //      that calls CreateRenderTextureCommand must store the id in a component. A duplicated entity keeps its
    //      RenderTextureComponent and ShadowOverrideComponent (they moved to OptionalComponents), and so do
    //      prefabs, copies and pastes, which also keep decals, fog volumes, reflection probes, reverb and weather zones,
    //      off-mesh links, navmesh volumes and invokers. A play-once billboard starts in the first frame in which it is
    //      visible and its entity active, wherever the camera looks, and isAnimationFinished is false until then (VK-1932).
    //      Changed layouts: components::BillboardComponent (animStartTime is a std::optional and runtime state, VK-1932),
    //      services::BillboardData (without it), types::RenderSettings (no lightStreaming, VK-1925; no lod3Distance,
    //      VK-1944), services::ShadowStats and services::BillboardRenderStats (VK-1925, VK-1943), the animation budget
    //      events and IAnimatorProvider::LODConfig (VK-1944), postprocess::UpscaleSupport (rayReconstruction, VK-1941),
    //      services::BatchUndoCommand, MoveFileUndoCommand and DeleteFileUndoCommand, and
    //      events::assetdb::RegenerateMetadataResult (VK-1930, VK-1933).
    //      Changed vtables: INavmeshService::update(bool playMode, float gameDelta) and
    //      IVolumetricNavService::update(float realDelta, float gameDelta) (VK-1931; an old call still compiles, because
    //      bool and float convert silently), IRenderTextureProvider and IRenderTextureService (setPriority, last).
    //      Removed: LightStreamingEvents.hpp, ILightStreamingService, ILightStreamingProvider,
    //      streaming::WeightedPriority, SetResourcePriorityCommand and CancelResourceLoadCommand (nothing handled them).
    //      New types: FileAddedNotification, SetRenderTextureUpdateModeCommand, SetRenderTexturePriorityCommand.
    // v31: one bump for the VK-1946..1991 batch. Every plugin rebuilds.
    //      New for plugins: vfLog* lines reach the editor's Console, its log file and logs_read, and follow the editor's
    //      log level (VK-1959). scene::isActiveInScene (scene/EditorSandbox.hpp) says whether an entity takes part in the
    //      game: a plugin that walks a component view skips what it refuses (switched-off entities, those below one, and
    //      a prefab or UI layer that is open in an editor window). scene::findGameCamera (scene/PrimaryCamera.hpp) is
    //      the camera the game renders through. _plugin_findAll no longer returns entities of an open prefab (VK-1967,
    //      VK-1968).
    //      Behaviour: AssetRef::resolve() gives the new path after a move, and its string is never freed. A plugin cannot
    //      call it, fromPath() or fromGUIDAndPath(), which are not inline (VK-1970). A reference to another entity is
    //      handle, uuid and name (scene/EntityReference.hpp), and copies made as one group point at each other. The
    //      children of a duplicate keep their names, only its top entity gets " (Copy)". Play keeps unsaved terrain
    //      (VK-1978): its ground cannot be edited in Play except through events::terrainEdit, and Stop undoes that. A
    //      plugin that adds an off-mesh link, area volume or obstacle component to an existing entity publishes
    //      events::navmesh::NavmeshSourceAddedNotification, or a baked navmesh takes it as baked. A scene bake of the
    //      navmesh is refused in Play, and the Runtime is always in Play (VK-1979). Collisions damage with
    //      DamageType::Collision, no longer with Any.
    //      FindEntitiesByNameQuery returns the topmost entity in the hierarchy first (VK-1963). The sounds of the
    //      scene's audio sources end at Stop, and their loops also at a delete and at a scene load. Additive scenes and
    //      streaming trigger zones end with their scene, and the unload of an additive scene is a delete: one
    //      EntityDeletedNotification for each entity. A sector that unloads sends one for each entity as well, with
    //      streamedOut. A tick of a behavior tree script may return "running" or "success", which always failed before.
    //      CreateWorldCommand returns false while a world is open. HLOD bakes (.vfHLOD version 2) have to be made again.
    //      Changed layouts: asset::AssetRef is 16 bytes, so every component that holds one changed. RenderTextureComponent
    //      (sourceCameraUUID), UIImageComponent and BillboardComponent (renderTextureSourceUUID), RenderTextureSlotBinding
    //      (sourceUUID), DestructibleComponent, DestructibleComponentData and DestructibleState (maxFragments replaces
    //      fragmentCount, no mode), WorldSectorComponent (openSectors), NavmeshObstacleComponent (no lastBakedPosition),
    //      ShadowOverrideComponent and ShadowOverrideData (no maxPages, softShadows, hasSoftShadowOverride),
    //      PreviewSandboxTagComponent and UIPreviewTagComponent (authoredActive), types::ShadowSettings (no
    //      globalLightSize, searchRadiusMultiplier, spotResolution, pointResolution), world::WorldDefinition,
    //      world::HLODProxyInfo, world::HLODSubmeshInfo, services::DebrisConfig (maxMovingTime),
    //      services::PropagationConfig (maxQueuedExplosions), navigation::NavmeshTileData and NavmeshTileIndex,
    //      memory::GpuAllocationStats, EntityDeletedNotification (streamedOut), GetEntitiesWithComponentQuery
    //      (sameSpaceAs), SaveSceneCommand (withWorld), SaveWorldCommand (no path), SaveTerrainCommand (no incremental),
    //      BeginTerrainLoadCommand (returns TerrainLoadOutcome), ExplosionDamageCommand (returns bool),
    //      InstantiateEntityFromJsonCommand (restoresDeleted), IsSceneLoadedQuery (orWaiting), WorldFlattenedNotification
    //      (sceneSaved), services::RenderTextureDebugInfo (drawn).
    //      Changed vtables: IOffScreenProvider (getRenderedTexture; prepareSceneData replaces prepareFrameMeshes,
    //      prepareFrameBillboards and prepareFrameText), IFileOperationsService (moveFiles), IRenderTextureProvider
    //      (setActive), ISceneService (getEntitiesWithComponent takes sameSpaceAs), IScriptingProvider
    //      (hasMethod takes the number of parameters).
    //      Removed: AssetRef::invalidateCache, AssetDatabase::getGUIDIgnoringCase (getGUID ignores the case of ASCII
    //      letters), FileMovedNotification and AssetPathChangedNotification (FilesMovedNotification and
    //      AssetPathsChangedNotification replace them; ReferencesUpdatedNotification follows once the
    //      files are rewritten), components::DestructionMode, components::VegetationComponent,
    //      SetBillboardMaxDistanceCommand (use SetDrawDistanceCommand), the decal render service with its events and
    //      provider (DecalRenderData is in services/data), DestructionTriggeredNotification::fragmentEntities,
    //      SaveSectorCommand, GetAlwaysLoadedMigrationCountQuery, HLODInvalidatedNotification, HLODProgressCallback,
    //      RemapTerrainEntitiesCommand, PollTerrainLoadCommand, streaming::AsyncLoadQueue::cancel (forget replaces it).
    //      New types: DuplicateEntitiesCommand, InstantiateEntitiesFromJsonCommand, MoveFilesCommand, GetMoveRefusalQuery,
    //      PrepareSceneFileCommand, WriteWorldFilesCommand, GetWorldJoinCountQuery, GetStaleHLODCountQuery,
    //      MarkTerrainsUnsavedCommand, KeepUnsavedTerrainCommand, TakeBackUnsavedTerrainCommand, GetUpscaleResultsQuery,
    //      SectorEntitySpawnedNotification, GetWorldCloseCheckQuery, GetClosedWorldQuery, IsFileOperationPendingQuery.
    constexpr uint32_t VF_PLUGIN_API_VERSION = 31;

}
