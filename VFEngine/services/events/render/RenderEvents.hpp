#pragma once
#include "../EventTypes.hpp"
#include "../../data/DTOs.hpp"
#include "../../data/AsyncLoadingTypes.hpp"
#include "../../data/ViewportReadbackTypes.hpp"
#include "../../providers/render/IOffScreenProvider.hpp"
#include "resource/Types.hpp"
#include "types/RenderSettings.hpp"
#include <glm/glm.hpp>
#include <optional>
#include <string>
#include <vector>

namespace events::render {

    struct SetIBLCommand : ICommand<bool> {
        std::string hdrPath;

        std::string_view getName() const override { return "SetIBL"; }
    };

    // VK-1574: live IBL knobs (no re-bake) — applied in the ambient block via the set-0 CameraUBO.
    struct SetIBLParamsCommand : ICommand<> {
        float intensity = 1.0f;
        float rotationDeg = 0.0f;
        glm::vec3 tint{1.0f};

        std::string_view getName() const override { return "SetIBLParams"; }
    };

    struct RemoveIBLCommand : ICommand<> {
        std::string_view getName() const override { return "RemoveIBL"; }
    };

    struct RemoveCameraCommand : ICommand<> {
        services::CameraId cameraId;

        std::string_view getName() const override { return "RemoveCamera"; }
    };

    struct UpdateIBLCameraCommand : ICommand<> {
        glm::mat4 viewMatrix;
        glm::mat4 projectionMatrix;

        std::string_view getName() const override { return "UpdateIBLCamera"; }
    };

    struct LoadEditorTextureCommand : ICommand<services::EditorTextureHandle> {
        std::string path;

        std::string_view getName() const override { return "LoadEditorTexture"; }
    };

    struct ReleaseEditorTextureCommand : ICommand<> {
        void* handle;

        std::string_view getName() const override { return "ReleaseEditorTexture"; }
    };

    struct LoadEditorTextureFromDataCommand : ICommand<services::EditorTextureHandle> {
        // ::resource - inside events::render, a bare "resource" finds events::resource (ResourceEvents.hpp) first.
        mutable ::resource::TextureData textureData;  // mutable to allow move from const ref

        std::string_view getName() const override { return "LoadEditorTextureFromData"; }
    };

    struct LoadEditorTextureAsyncCommand : ICommand<> {
        void* instanceId;
        std::string path;
        bool isHDR = false;

        std::string_view getName() const override { return "LoadEditorTextureAsync"; }
    };

    struct CancelTextureLoadingCommand : ICommand<> {
        void* instanceId;

        std::string_view getName() const override { return "CancelTextureLoading"; }
    };

    struct UpdateMeshCameraCommand : ICommand<> {
        glm::mat4 viewMatrix;
        glm::mat4 projectionMatrix;
        glm::vec3 cameraPosition;
        float time = 0.0f;

        std::string_view getName() const override { return "UpdateMeshCamera"; }
    };

    struct CameraPositionUpdatedNotification : INotification {
        glm::vec3 position{0.0f};

        std::string_view getName() const override { return "CameraPositionUpdated"; }
    };

    struct SetShowBillboardIconsCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowBillboardIcons"; }
    };

    struct SetShowDebugRenderingCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowDebugRendering"; }
    };

    struct SetShowGridCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowGrid"; }
    };

    struct SetShowPhysicsDebugCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowPhysicsDebug"; }
    };

    struct SetViewModeCommand : ICommand<> {
        uint32_t mode;  // 0=Color, 1=Meshlet, 2=LOD, 3=Mipmap, 4=Cluster

        std::string_view getName() const override { return "SetViewMode"; }
    };

    struct LoadBillboardAtlasCommand : ICommand<bool> {
        std::string atlasPath;

        std::string_view getName() const override { return "LoadBillboardAtlas"; }
    };

    struct GetTextureLoadingProgressQuery : IQuery<services::TextureLoadingProgress> {
        void* instanceId;

        std::string_view getName() const override { return "GetTextureLoadingProgress"; }
    };

    struct GetLoadedTextureHandleQuery : IQuery<services::EditorTextureHandle> {
        void* instanceId;

        std::string_view getName() const override { return "GetLoadedTextureHandle"; }
    };

    struct GetViewportTextureQuery : IQuery<services::ViewportTextureHandle> {
        std::string_view getName() const override { return "GetViewportTexture"; }
    };

    // VK-1651: one-shot GPU readback of the editor viewport. The copy is recorded
    // after settleFrames more viewport renders (so edits made just before the
    // request are visible) and completes once that frame's fence is waited.
    // Returns a ticket (0 = no provider); a new request replaces a pending one.
    struct RequestViewportReadbackCommand : ICommand<uint64_t> {
        uint32_t settleFrames = 2;

        std::string_view getName() const override { return "RequestViewportReadback"; }
    };

    // Polls a ticket. Pending until the pixels are on the CPU; Ready hands the
    // pixels over once (the ticket is consumed); Failed for unknown/replaced tickets.
    struct TakeViewportReadbackQuery : IQuery<services::ViewportReadbackResult> {
        uint64_t ticket = 0;

        std::string_view getName() const override { return "TakeViewportReadback"; }
    };

    struct GetMeshBoundingBoxQuery : IQuery<std::optional<services::MeshBoundingBox>> {
        std::string meshPath;

        std::string_view getName() const override { return "GetMeshBoundingBox"; }
    };

    struct GetShowBillboardIconsQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowBillboardIcons"; }
    };

    struct GetShowDebugRenderingQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowDebugRendering"; }
    };

    struct GetShowGridQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowGrid"; }
    };

    struct GetShowPhysicsDebugQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowPhysicsDebug"; }
    };

    struct GetViewModeQuery : IQuery<uint32_t> {
        std::string_view getName() const override { return "GetViewMode"; }
    };

    struct SetShowShadowDebugCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowShadowDebug"; }
    };

    struct GetShowShadowDebugQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowShadowDebug"; }
    };

    struct SetShowWireframeCommand : ICommand<> {
        bool show = false;

        std::string_view getName() const override { return "SetShowWireframe"; }
    };

    struct GetShowWireframeQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowWireframe"; }
    };

    struct SetShowOverdrawCommand : ICommand<> {
        bool show = false;

        std::string_view getName() const override { return "SetShowOverdraw"; }
    };

    struct GetShowOverdrawQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowOverdraw"; }
    };

    struct GetCullingStatsQuery : IQuery<services::CullingDebugStats> {
        std::string_view getName() const override { return "GetCullingStats"; }
    };

    // VK-1816
    struct GetTerrainDrawHealthQuery : IQuery<services::TerrainDrawHealth> {
        std::string_view getName() const override { return "GetTerrainDrawHealth"; }
    };

    struct ApplyShadowSettingsCommand : ICommand<> {
        types::RenderSettings settings;

        std::string_view getName() const override { return "ApplyShadowSettings"; }
    };

    struct GetShadowStatsQuery : IQuery<services::ShadowStats> {
        std::string_view getName() const override { return "GetShadowStats"; }
    };

    struct GetRTShadowStatsQuery : IQuery<types::RTShadowStats> {
        std::string_view getName() const override { return "GetRTShadowStats"; }
    };

    struct GetGPUPipelineStatusQuery : IQuery<services::GPUPipelineStatus> {
        std::string_view getName() const override { return "GetGPUPipelineStatus"; }
    };

    struct SetFrustumCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetFrustumCulling"; }
    };

    struct SetOcclusionCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetOcclusionCulling"; }
    };

    struct SetLODSelectionCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetLODSelection"; }
    };

    struct SetMeshletFrustumCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetMeshletFrustumCulling"; }
    };

    struct SetMeshletBackfaceCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetMeshletBackfaceCulling"; }
    };

    struct SetMeshletOcclusionCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetMeshletOcclusionCulling"; }
    };

    struct SetTerrainFrustumCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetTerrainFrustumCulling"; }
    };

    struct SetTerrainMeshletCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetTerrainMeshletCulling"; }
    };

    struct SetDistanceCullingCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetDistanceCulling"; }
    };

    struct SetDrawDistanceCommand : ICommand<> {
        uint32_t category; // 0=StaticMesh, 1=Terrain, 2=Foliage, 3=VFX, 4=Decals
        float distance;

        std::string_view getName() const override { return "SetDrawDistance"; }
    };

    struct SetShadowDistanceMultiplierCommand : ICommand<> {
        float multiplier;

        std::string_view getName() const override { return "SetShadowDistanceMultiplier"; }
    };

    // VK-1582: global foliage density scale [0,1]. Scales the rendered instanced-foliage count.
    struct SetFoliageDensityScaleCommand : ICommand<> {
        float scale;

        std::string_view getName() const override { return "SetFoliageDensityScale"; }
    };

    struct SetLODCrossfadeCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetLODCrossfade"; }
    };

    struct SetGlobalLodBiasCommand : ICommand<> {
        float bias;

        std::string_view getName() const override { return "SetGlobalLodBias"; }
    };

    struct SetWBOITCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetWBOIT"; }
    };

    struct SetTerrainRenderingEnabledCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetTerrainRenderingEnabled"; }
    };

    struct SetTerrainLODBiasCommand : ICommand<> {
        float bias;

        std::string_view getName() const override { return "SetTerrainLODBias"; }
    };

    struct SetTerrainErrorThresholdCommand : ICommand<> {
        float threshold;

        std::string_view getName() const override { return "SetTerrainErrorThreshold"; }
    };

    struct SetTerrainTextureScaleCommand : ICommand<> {
        float scale;

        std::string_view getName() const override { return "SetTerrainTextureScale"; }
    };

    struct SetShowNavmeshDebugCommand : ICommand<> {
        bool show;

        std::string_view getName() const override { return "SetShowNavmeshDebug"; }
    };

    struct GetShowNavmeshDebugQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetShowNavmeshDebug"; }
    };

    // Editor override for the plugin world-space mask (VK-1359) — flips the runtime
    // enabled flag in the mask params UBO, no pipeline recreate.
    struct SetWorldMaskDebugEnabledCommand : ICommand<> {
        bool enabled;

        std::string_view getName() const override { return "SetWorldMaskDebugEnabled"; }
    };

    struct GetWorldMaskDebugEnabledQuery : IQuery<bool> {
        std::string_view getName() const override { return "GetWorldMaskDebugEnabled"; }
    };

    struct UpdateNavmeshDebugMeshCommand : ICommand<> {
        std::vector<glm::vec3> vertices;
        std::vector<uint32_t> indices;

        std::string_view getName() const override { return "UpdateNavmeshDebugMesh"; }
    };

    struct ClearNavmeshDebugMeshCommand : ICommand<> {
        std::string_view getName() const override { return "ClearNavmeshDebugMesh"; }
    };

    struct SetUIViewportOffsetCommand : ICommand<> {
        glm::vec2 offset{0.0f, 0.0f};
        glm::vec2 panelSize{0.0f, 0.0f};

        std::string_view getName() const override { return "SetUIViewportOffset"; }
    };

    struct PlayViewportRectChangedNotification : INotification {
        glm::vec2 offset{0.0f, 0.0f};
        glm::vec2 panelSize{0.0f, 0.0f};

        std::string_view getName() const override { return "PlayViewportRectChanged"; }
    };

}
