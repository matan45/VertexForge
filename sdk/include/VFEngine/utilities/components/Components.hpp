#pragma once
#include "CoreComponents.hpp"
#include "MediaComponents.hpp"
#include "PhysicsComponents.hpp"
#include "PhysicsAnimationComponent.hpp"
#include "LightTextComponents.hpp"
#include "TerrainComponents.hpp"
#include "OceanComponents.hpp"
#include "UIComponents.hpp"
#include "NavmeshComponents.hpp"
#include "ControllerComponents.hpp"
#include "IKComponent.hpp"
#include "VegetationComponents.hpp"
#include "MeshBrushComponents.hpp"
#include "RoadComponents.hpp"
#include "DecalComponents.hpp"
#include "VolumetricComponents.hpp"
#include "WeatherComponents.hpp"
#include "DestructionComponents.hpp"

#include <type_traits>

namespace components
{
    // VK-1433 Phase 4 — marks the Prefab Rig Preview window's transient editing sandbox root.
    // Mirrors UIPreviewTagComponent: the sandbox subtree is editor-only — the scene serializer
    // skips it (so it never bakes into the user's saved scene) and the .vfPrefab serializer
    // normalizes a tagged root back to isActive=true (the window holds the root inactive so the
    // main passes ignore it, but a saved prefab must instantiate visible). Never serialized;
    // lives only while a Prefab Rig Preview window is open, and gives the window an exact
    // teardown handle on close.
    struct PreviewSandboxTagComponent
    {
    };

    using OptionalComponents = entt::type_list<IBLComponent, CameraComponent, MeshComponent, MaterialComponent,
                                               BillboardComponent, AudioSource2DComponent, AudioSource3DComponent,
                                               ScriptComponent, ColliderComponent, RigidBodyComponent, AnimatorComponent,
                                               VehicleComponent, PhysicsAnimationComponent,
                                               VFXComponent, VFXSequenceComponent, DirectionalLightComponent, PointLightComponent,
                                               SpotLightComponent, TerrainComponent, TerrainTileComponent,
                                               OceanComponent, TextComponent,
                                               UICanvasComponent, UIRectComponent, UIImageComponent, UIScrollComponent,
                                               UILayoutGroupComponent, UILabelComponent, UIButtonComponent,
                                               UITextInputComponent, UIDropdownComponent,
                                               UITabsComponent, UISliderComponent,
                                               UICheckboxComponent, UIProgressBarComponent, UIMaskComponent,
                                               UIDraggableComponent, UIDropTargetComponent, UIAnimationComponent,
                                               UIStyleComponent, UITooltipComponent, UIWindowComponent,
                                               UIListViewComponent,
                                               SocketAttachmentComponent, SocketOverrideComponent,
                                               NavmeshAgentComponent, NavmeshComponent, OffMeshLinkComponent, NavmeshObstacleComponent, NavmeshModifierVolumeComponent, NavInvokerComponent, ControllerComponent,
                                               NavRouteComponent, // VK-1660
                                               IKTargetComponent, WorldSectorComponent,
                                               // VK-1597: a duplicated landmark must keep its
                                               // always-loaded pin, or the copy silently starts
                                               // getting bucketed and unloaded.
                                               StreamingPolicyComponent,
                                               GrassComponent, MeshBrushInstanceComponent,
                                               // VK-1621
                                               RoadSplineComponent,
                                               BehaviorTreeComponent, DecalComponent, ReverbZoneComponent,
                                               FogVolumeComponent, ReflectionProbeComponent,
                                               VolumetricNavVolumeComponent, VolumetricAgentComponent,
                                               WeatherZoneComponent,
                                               DestructibleComponent, FragmentComponent,
                                               // VK-1606. BuoyancyComponent was missing from this
                                               // list, so duplicating a buoyant entity silently
                                               // dropped its hull tuning — cloning folds over
                                               // exactly this type_list (see ComponentClone.hpp).
                                               BuoyancyComponent, WaterWakeEmitterComponent,
                                               // VK-1607
                                               WaterBodyComponent>;

    // VK-1825: the component types OptionalComponents leaves out (clone code folds over OptionalComponents, so it stays
    // as it is). They come first in AllEngineComponents, so scene::warmComponentPools creates their pools first and
    // EnTT, which walks pools in reverse creation order on destroy and clear, still removes them last.
    using CorePoolComponents = entt::type_list<TransformComponent, WorldTransformComponent, ParentComponent,
                                               ChildrenComponent, NameComponent, UUIDComponent, PrefabInstanceComponent,
                                               AdditiveSceneComponent, HLODProxyComponent, RenderTextureComponent,
                                               ShadowOverrideComponent, TerrainColliderComponent,
                                               TerrainTileColliderDebugComponent, UIPreviewTagComponent,
                                               UIListItemComponent, VegetationComponent, PreviewSandboxTagComponent>;

    // VK-1825: every engine component type. scene::warmComponentPools creates all their pools on the main thread at
    // startup, so no frame task or render-thread view inserts into the registry's pool map (the VK-1820 crash).
    // test_component_pool_warmup.cpp fails when a component struct defined under utilities/components/ is missing.
    using AllEngineComponents = entt::type_list_cat_t<CorePoolComponents, OptionalComponents>;
    static_assert(std::is_same_v<AllEngineComponents, entt::type_list_unique_t<AllEngineComponents>>,
                  "AllEngineComponents lists a component type twice");

    // VK-1825: registry context variables (registry.ctx().emplace<T>()) the render thread and the UI services create on
    // first use; warmed with the pools.
    using WarmedContextTypes = entt::type_list<UIModalState, UITooltipState, UIPointerState>;
}
