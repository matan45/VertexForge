#pragma once
#include "Components.hpp"
#include "../scene/Entity.hpp"

#include <entt/entt.hpp>
#include <type_traits>
#include <utility>

// Centralized entity-component cloning for VK-1343.
//
// Duplicating an entity used to hand-copy a fixed component list, silently dropping UI and
// other registered components. This facility folds over components::OptionalComponents (the
// single component inventory) and value-copies every present component, resetting runtime-only
// fields to match serialization deserialize semantics.
//
// ScriptComponent is intentionally excluded - the caller reattaches scripts through the
// scripting system so runtime script instances are created. Dispatcher-dependent side-effects
// (e.g. the MeshComponent GPU-registration notification) also stay in the caller, since this
// header lives in Utilities and must not depend on the services event layer.
namespace components
{
    // Customization point: reset runtime-only fields after a value-copy. Default is a no-op for
    // components that hold only authored config. Specializations below mirror the corresponding
    // deserialize functions in utilities/serialization/SceneSerializeUI*.cpp.
    template <typename T>
    inline void resetClonedRuntimeState(T&)
    {
    }

    template <>
    inline void resetClonedRuntimeState<CameraComponent>(CameraComponent& c)
    {
        c.isPrimary = false; // never duplicate primary-camera status
        c.updateProjectionMatrix();
    }

    template <>
    inline void resetClonedRuntimeState<BillboardComponent>(BillboardComponent& c)
    {
        c.animStartTime.reset(); // VK-1932: the copy starts its own animation
    }

    template <>
    inline void resetClonedRuntimeState<UIImageComponent>(UIImageComponent& c)
    {
        c.renderTextureSource = entt::null; // keep renderTextureSourceName for later resolution
        c.externalTextureKey.clear();       // VK-1488: a clone must not inherit the source's live plugin-texture binding
    }

    template <>
    inline void resetClonedRuntimeState<MaterialComponent>(MaterialComponent& c)
    {
        // VK-1418: keep sourceName (resolved later) but drop the stale source handle on clone.
        for (auto& [slotKey, binding] : c.renderTextureSlotBindings)
        {
            binding.source = entt::null;
        }
    }

    template <>
    inline void resetClonedRuntimeState<RenderTextureComponent>(RenderTextureComponent& c)
    {
        // The live texture belongs to the source: its id is the record of who owns it.
        c.textureId = rendertexture::INVALID_RENDER_TEXTURE_ID;
        c.needsRender = true;
        c.timeSinceLastRender = 0.0f;
    }

    template <>
    inline void resetClonedRuntimeState<MeshBrushInstanceComponent>(MeshBrushInstanceComponent& c)
    {
        // VK-1570: brushGroupId is a per-(palette,sector) provenance hash of the SOURCE instance.
        // A clone lives at a different position/sector, so the copied id is stale — zero it. The
        // scene-load rebuild recovers grouping from the entity's parent, not this field, so this
        // is purely belt-and-suspenders against any future consumer trusting brushGroupId.
        c.brushGroupId = 0;
    }

    template <>
    inline void resetClonedRuntimeState<PhysicsAnimationComponent>(PhysicsAnimationComponent& c)
    {
        // VK-1437: mirror the deserialize reset in SceneSerializePhysicsAnimation.cpp so a duplicated
        // entity never inherits the source's live ragdoll/blend state. Authored physicsAnimationRef +
        // config carry over unchanged.
        c.currentMode = c.config.defaultMode;
        c.isInitialized = false;
        c.transitionProgress = 0.0f;
        c.ragdollCollisionGroup = 0;
        c.globalMotorStrength = 1.0f;
        c.ragdollSettled = false;
        c.overrideBoneMatrices.clear();
        c.capturedPoseMatrices.clear();
        c.blendOutProgress = 1.0f;
    }

    template <>
    inline void resetClonedRuntimeState<ControllerComponent>(ControllerComponent& c)
    {
        // VK-1606: a duplicated character must not start life believing it is already in the water -
        // isSwimming feeds the locomotion state and the buoyancy branch, so an inherited `true`
        // would make the clone swim through the air until the first submersion sample corrects it.
        // Deliberately narrow: the older runtime fields (isGrounded, currentVelocity, ...) are left
        // exactly as they were, since changing them would alter existing duplication behaviour.
        c.isSwimming = false;
        c.submersion = 0.0f;
    }

    template <>
    inline void resetClonedRuntimeState<VFXComponent>(VFXComponent& c)
    {
        // VK-1438: mirror the deserialize reset in SceneSerializePhysicsAnimation.cpp:290-291 so a
        // duplicated entity never inherits the source's live VFX instance. Authored vfxRef + config
        // (autoPlay/loop/priority/cameraRelative) carry over unchanged.
        c.runtimeInstanceId = 0;
        c.isPlaying = false;
    }

    template <>
    inline void resetClonedRuntimeState<VFXSequenceComponent>(VFXSequenceComponent& c)
    {
        // VK-1438: mirror the deserialize reset in SceneSerializePhysicsAnimation.cpp:351 so a
        // duplicated entity never inherits the source's live combo. Authored sequenceRef + triggers
        // + config carry over unchanged.
        c.runtimeComboId = 0;
    }

    template <>
    inline void resetClonedRuntimeState<ReflectionProbeComponent>(ReflectionProbeComponent& c)
    {
        // VK-1577: mirror the deserialize reset in SceneSerializePhysics.cpp. Probe cubemaps are
        // baked at runtime and live only in GPU memory, so a duplicated probe owns no capture —
        // it must re-bake even when the source it was cloned from was already clean.
        c.dirty = true;
    }

    template <>
    inline void resetClonedRuntimeState<UIScrollComponent>(UIScrollComponent& c)
    {
        c.scrollOffset = {0.0f, 0.0f};
        c.contentSize = {0.0f, 0.0f};
        c.viewportSize = {0.0f, 0.0f};
        c.computedScissorRect = {0.0f, 0.0f, 0.0f, 0.0f};
        c.isDragging = false;
        c.dragAxis = 0;
        c.dragStartScrollOffset = {0.0f, 0.0f};
        c.dragStartMousePos = {0.0f, 0.0f};
    }

    template <>
    inline void resetClonedRuntimeState<UIButtonComponent>(UIButtonComponent& c)
    {
        c.currentState = UIButtonState::Normal;
        c.currentDisplayColor = c.normalColor;
    }

    template <>
    inline void resetClonedRuntimeState<UITextInputComponent>(UITextInputComponent& c)
    {
        c.currentState = UITextInputState::Normal;
        c.cursorPosition = 0;
        c.selectionStart = -1;
        c.selectionEnd = -1;
        c.caretBlinkTimer = 0.0f;
        c.caretVisible = true;
        c.currentDisplayColor = c.normalColor;
        c.scrollOffsetX = 0.0f;
    }

    template <>
    inline void resetClonedRuntimeState<UICheckboxComponent>(UICheckboxComponent& c)
    {
        c.currentState = UICheckboxState::Normal;
        c.currentDisplayColor = c.isChecked ? c.checkedColor : c.uncheckedColor;
    }

    template <>
    inline void resetClonedRuntimeState<UIDropdownComponent>(UIDropdownComponent& c)
    {
        c.currentState = UIDropdownState::Normal;
        c.isOpen = false;
        c.hoveredOptionIndex = -1;
        c.currentDisplayColor = c.normalColor;
        c.listScrollOffset = 0.0f;
        // activeDropdownEntity is a class static, not part of the object value - leave it alone.
    }

    template <>
    inline void resetClonedRuntimeState<UITabsComponent>(UITabsComponent& c)
    {
        c.previousTabIndex = -1;
        c.scopedAppliedTabIndex = -1;
    }

    template <>
    inline void resetClonedRuntimeState<UISliderComponent>(UISliderComponent& c)
    {
        c.currentState = UISliderState::Normal;
        c.currentHandleDisplayColor = c.handleNormalColor;
        c.isDragging = false;
        c.dragStartMousePos = {0.0f, 0.0f};
        c.dragStartValue = 0.0f;
    }

    template <>
    inline void resetClonedRuntimeState<UIProgressBarComponent>(UIProgressBarComponent& c)
    {
        c.displayValue = c.value;
        c.completedFired = (c.value >= c.maxValue);
    }

    template <>
    inline void resetClonedRuntimeState<UIDraggableComponent>(UIDraggableComponent& c)
    {
        c.isDragging = false;
        c.dragStartMousePos = {0.0f, 0.0f};
        c.dragStartEntityPos = {0.0f, 0.0f};
        c.currentGhostPos = {0.0f, 0.0f};
        c.ghostSize = {0.0f, 0.0f};
        // activeDragEntity is a class static, not part of the object value - leave it alone.
    }

    template <>
    inline void resetClonedRuntimeState<UIDropTargetComponent>(UIDropTargetComponent& c)
    {
        c.isHighlighted = false;
        c.isRejected = false;
    }

    template <>
    inline void resetClonedRuntimeState<UIWindowComponent>(UIWindowComponent& c)
    {
        c.isDraggingWindow = false;
        c.dragStartMousePos = {0.0f, 0.0f};
        c.dragStartAnchoredPos = {0.0f, 0.0f};
        c.closeHovered = false;
    }

    template <>
    inline void resetClonedRuntimeState<UIListViewComponent>(UIListViewComponent& c)
    {
        // Instances belong to the source list; the clone rebuilds its own.
        c.itemInstances.clear();
        c.pool.clear();
        c.selectedIndex = -1;
        c.needsReconcile = true;
    }

    template <>
    inline void resetClonedRuntimeState<UIAnimationComponent>(UIAnimationComponent& c)
    {
        c.isPlaying = false;
        c.isPaused = false;
        c.elapsedTime = 0.0f;
        c.startedFired = false;
        c.completedFired = false;
    }

    namespace detail
    {
        template <typename T>
        inline void cloneOne(const scene::Entity& src, scene::Entity& dst)
        {
            // Scripts are reattached by the caller (via the scripting system), not value-copied.
            if constexpr (std::is_same_v<T, ScriptComponent>)
            {
                return;
            }
            else
            {
                if (src.hasComponent<T>())
                {
                    T copy = src.getComponent<T>();
                    resetClonedRuntimeState<T>(copy);
                    dst.addOrReplaceComponent<T>(std::move(copy));
                }
            }
        }

        template <typename... Ts>
        inline void cloneAll(const scene::Entity& src, scene::Entity& dst, entt::type_list<Ts...>)
        {
            (cloneOne<Ts>(src, dst), ...);
        }
    }

    // Copies every present optional component from src to dst (excluding ScriptComponent),
    // resetting runtime-only fields. UUID/Name/Parent/Children/Transform are not in
    // OptionalComponents and are therefore left untouched - the caller owns identity and
    // hierarchy. New components are picked up automatically once added to OptionalComponents.
    inline void cloneOptionalComponents(const scene::Entity& src, scene::Entity& dst)
    {
        detail::cloneAll(src, dst, OptionalComponents{});
    }
}
