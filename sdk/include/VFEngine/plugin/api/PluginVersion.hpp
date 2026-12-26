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
    constexpr uint32_t VF_PLUGIN_API_VERSION = 29;

}
