#pragma once
#include <memory>
#include <functional>

namespace services
{
    class IOffScreenProvider;
    class IEditorTextureProvider;
    class IMaterialPreviewProvider;
    class IMeshPreviewProvider;
    class IAnimationPreviewProvider;
    class IPrefabRigPreviewProvider;
    class IUILayerPreviewProvider;
    class IVFXPreviewProvider;
    class IVFXRuntimeProvider;
    class IAudioProvider;
    class IScriptingProvider;
    class IPhysicsProvider;
    class INavmeshProvider;
    class IAnimatorProvider;
    class ISocketProvider;
    class IIKProvider;
    class ITerrainRenderProvider;
    class ITerrainRaycastProvider;
    class ITerrainBrushComputeProvider;
    class IPostProcessProvider;
    class IOceanRenderProvider;
    class IRenderTextureProvider;
    class IRenderHookProvider;
    class ICustomPipelineProvider;
    class IPostProcessEffectProvider;
    class IPluginTextureProvider;
    class IDebugDrawProvider;
    class IGrassRenderProvider;
    class IBillboardRenderProvider;
    class IDecalRenderProvider;
    class ILightStreamingProvider;
    class IHLODMeshProvider;
    class IGIProvider;
    class IBehaviorTreeProvider;
    class IEQSProvider;
    class IVolumetricNavProvider;
    class IRuntimePickerProvider;
}

namespace window
{
    class Window;
}

namespace scene
{
    class SceneGraphSystem;
}

namespace controllers
{
    class CoreInterface;
    class OffScreen;
}

namespace types
{
    enum class PresentMode : uint8_t;
    enum class MsaaSamples : uint8_t;
}

namespace core
{
    class OffScreenAdapter;
    class EditorTextureAdapter;
    class MaterialPreviewAdapter;
    class MeshPreviewAdapter;
    class ThumbnailRenderAdapter;
    class AnimationAuthoringAdapter;
    class ValidationDiagnosticsAdapter;
    class AnimationPreviewAdapter;
    class PrefabRigPreviewAdapter;
    class UILayerPreviewAdapter;
    class VFXPreviewAdapter;
    class VFXRuntimeAdapter;
    class AudioAdapter;
    class ScriptingAdapter;
    class PhysicsAdapter;
    class NavmeshAdapter;
    class AnimatorAdapter;
    class SocketAdapter;
    class IKAdapter;
    class TerrainRenderAdapter;
    class TerrainRaycastAdapter;
    class TerrainBrushComputeAdapter;
    class PostProcessAdapter;
    class OceanRenderAdapter;
    class RenderTextureAdapter;
    class RenderHookAdapter;
    class CustomPipelineAdapter;
    class PostProcessEffectAdapter;
    class PluginTextureAdapter;
    class DebugDrawAdapter;
    class PipelineWarmupAdapter;

    namespace adapters
    {
        class GrassRenderAdapter;
        class BillboardRenderAdapter;
        class DecalRenderAdapter;
        class LightStreamingAdapter;
        class HLODMeshAdapter;
        class GIAdapter;
    }
    class BehaviorTreeAdapter;
    class EQSAdapter;
    class VolumetricNavAdapter;
    class RuntimePickerAdapter;

    class EditorBootstrap
    {
    private:
        std::unique_ptr<::controllers::CoreInterface> coreInterface;
        std::unique_ptr<::controllers::OffScreen> offScreen;

        std::unique_ptr<OffScreenAdapter> offScreenAdapter;
        std::unique_ptr<EditorTextureAdapter> textureAdapter;
        std::unique_ptr<MaterialPreviewAdapter> materialPreviewAdapter;
        std::unique_ptr<MeshPreviewAdapter> meshPreviewAdapter;
        std::unique_ptr<ThumbnailRenderAdapter> thumbnailRenderAdapter;
        std::unique_ptr<AnimationAuthoringAdapter> animationAuthoringAdapter;
        std::unique_ptr<ValidationDiagnosticsAdapter> validationDiagnosticsAdapter;
        std::unique_ptr<AnimationPreviewAdapter> animationPreviewAdapter;
        std::unique_ptr<PrefabRigPreviewAdapter> prefabRigPreviewAdapter;
        std::unique_ptr<UILayerPreviewAdapter> uiLayerPreviewAdapter;
        std::unique_ptr<VFXPreviewAdapter> vfxPreviewAdapter;
        std::unique_ptr<VFXRuntimeAdapter> vfxRuntimeAdapter;
        std::unique_ptr<AudioAdapter> audioAdapter;
        std::unique_ptr<ScriptingAdapter> scriptingAdapter;
        std::unique_ptr<PhysicsAdapter> physicsAdapter;
        std::unique_ptr<NavmeshAdapter> navmeshAdapter;
        std::unique_ptr<AnimatorAdapter> animatorAdapter;
        std::unique_ptr<SocketAdapter> socketAdapter;
        std::unique_ptr<IKAdapter> ikAdapter;
        std::unique_ptr<TerrainRenderAdapter> terrainRenderAdapter;
        std::unique_ptr<TerrainRaycastAdapter> terrainRaycastAdapter;
        std::unique_ptr<TerrainBrushComputeAdapter> terrainBrushComputeAdapter;
        std::unique_ptr<PostProcessAdapter> postProcessAdapter;
        std::unique_ptr<OceanRenderAdapter> oceanRenderAdapter;
        std::unique_ptr<RenderTextureAdapter> renderTextureAdapter;
        std::unique_ptr<RenderHookAdapter> renderHookAdapter;
        std::unique_ptr<CustomPipelineAdapter> customPipelineAdapter;
        std::unique_ptr<PostProcessEffectAdapter> postProcessEffectAdapter;
        std::unique_ptr<PluginTextureAdapter> pluginTextureAdapter;
        std::unique_ptr<DebugDrawAdapter> debugDrawAdapter;
        std::unique_ptr<PipelineWarmupAdapter> pipelineWarmupAdapter;
        std::unique_ptr<adapters::GrassRenderAdapter> grassRenderAdapter;
        std::unique_ptr<adapters::BillboardRenderAdapter> billboardRenderAdapter;
        std::unique_ptr<adapters::DecalRenderAdapter> decalRenderAdapter;
        std::unique_ptr<adapters::LightStreamingAdapter> lightStreamingAdapter;
        std::unique_ptr<adapters::HLODMeshAdapter> hlodMeshAdapter;
        std::unique_ptr<adapters::GIAdapter> giAdapter;
        std::unique_ptr<BehaviorTreeAdapter> behaviorTreeAdapter;
        std::unique_ptr<EQSAdapter> eqsAdapter;                   // VK-1660: was never constructed
        std::unique_ptr<VolumetricNavAdapter> volumetricNavAdapter; // VK-1660: was never constructed
        std::unique_ptr<RuntimePickerAdapter> runtimePickerAdapter;

    public:
        explicit EditorBootstrap();
        ~EditorBootstrap();

        EditorBootstrap(const EditorBootstrap&) = delete;
        EditorBootstrap& operator=(const EditorBootstrap&) = delete;

        void init();

        void run() const;

        void cleanUp();

        // === Provider Accessors ===

        services::IOffScreenProvider* getOffScreenProvider();

        services::IEditorTextureProvider* getEditorTextureProvider();

        services::IMaterialPreviewProvider* getMaterialPreviewProvider();

        services::IMeshPreviewProvider* getMeshPreviewProvider();

        services::IAnimationPreviewProvider* getAnimationPreviewProvider();

        services::IPrefabRigPreviewProvider* getPrefabRigPreviewProvider();

        services::IUILayerPreviewProvider* getUILayerPreviewProvider();

        services::IVFXPreviewProvider* getVFXPreviewProvider();

        services::IVFXRuntimeProvider* getVFXRuntimeProvider();

        services::IAudioProvider* getAudioProvider();

        services::IScriptingProvider* getScriptingProvider();

        services::IPhysicsProvider* getPhysicsProvider();

        services::INavmeshProvider* getNavmeshProvider();

        services::IAnimatorProvider* getAnimatorProvider();

        services::ISocketProvider* getSocketProvider();

        services::IIKProvider* getIKProvider();

        // For late binding - allows EditorHandler to connect TerrainService
        TerrainRenderAdapter* getTerrainRenderAdapterInternal();

        services::ITerrainRaycastProvider* getTerrainRaycastProvider();

        services::ITerrainBrushComputeProvider* getTerrainBrushComputeProvider();

        services::IPostProcessProvider* getPostProcessProvider();

        services::IRenderTextureProvider* getRenderTextureProvider();

        services::IRenderHookProvider* getRenderHookProvider();

        services::ICustomPipelineProvider* getCustomPipelineProvider();

        services::IPostProcessEffectProvider* getPostProcessEffectProvider();

        services::IPluginTextureProvider* getPluginTextureProvider();

        services::IDebugDrawProvider* getDebugDrawProvider();

        // For late binding - allows EditorHandler to connect OceanService
        OceanRenderAdapter* getOceanRenderAdapterInternal();

        services::IGrassRenderProvider* getGrassRenderProvider();

        services::IBillboardRenderProvider* getBillboardRenderProvider();

        services::IDecalRenderProvider* getDecalRenderProvider();

        services::ILightStreamingProvider* getLightStreamingProvider();
        services::IHLODMeshProvider* getHLODMeshProvider();

        services::IGIProvider* getGIProvider();

        services::IBehaviorTreeProvider* getBehaviorTreeProvider();

        services::IEQSProvider* getEQSProvider();

        services::IVolumetricNavProvider* getVolumetricNavProvider();

        services::IRuntimePickerProvider* getRuntimePickerProvider();

        // === Other Accessors ===

        window::Window* getWindow();

        std::shared_ptr<scene::SceneGraphSystem> getSceneGraphSystem();

        // === Frame Callbacks ===

        void setFrameCallback(std::function<void()> callback);
        void setPostUpdateCallback(std::function<void()> callback);
        void triggerResize();
        void applyDisplaySettings(types::PresentMode presentMode, types::MsaaSamples msaa);

        // Set callback to run on the render thread before swapchain present
        void setPreRenderCallback(std::function<void()> callback);

        // Stop the render thread and wait for GPU idle. Call before destroying GPU resources.
        void stopRenderThread();

        // Get internal frame step functions for task graph orchestration
        std::function<void()> getSceneGraphUpdateFn() const;
        std::function<void()> getImguiDrawFn() const;
        std::function<void()> getRenderFn() const;
    };
}
