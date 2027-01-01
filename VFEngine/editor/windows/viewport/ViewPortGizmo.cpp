#include "ViewPortGizmo.hpp"
#include "GroupTransformMath.hpp"
#include "SceneEntityTransformUndo.hpp"
#include "../../camera/EditorCamera.hpp"
#include "../../selection/SceneSelection.hpp"
#include "../../selection/SelectionPolicy.hpp"
#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/editor/SculptModeEvents.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/project/SceneEvents.hpp"
#include "math/TransformUtils.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "data/EntityConversion.hpp"
#include <imgui.h>
#include <glm/gtc/type_ptr.hpp>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

namespace windows
{
    namespace
    {
        // The matrix the entity's local transform is relative to, so that frame * local is where the entity is drawn.
        glm::mat4 localFrame(services::EntityHandle handle, const glm::mat4& localMatrix)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = services::internal::fromHandle(handle);

            // A socket moves the entity without being its parent: only the drawn matrix tells where it is.
            const auto* socket = registry.try_get<components::SocketAttachmentComponent>(entity);
            const auto* world = registry.try_get<components::WorldTransformComponent>(entity);
            if (socket && socket->isActive && socket->parentEntity != entt::null && world)
                return world->worldMatrix * glm::inverse(localMatrix);

            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            if (!parent || !registry.valid(parent->parent)) return glm::mat4(1.0f);
            const auto* parentWorld = registry.try_get<components::WorldTransformComponent>(parent->parent);
            return parentWorld ? parentWorld->worldMatrix : glm::mat4(1.0f);
        }
    }

    void ViewPortGizmo::draw(const editor::EditorCamera& camera)
    {
        // Sampled before Manipulate: reflects the drag state as of last frame.
        const bool usingGizmo = ImGuizmo::IsUsing();

        // Falling edge FIRST, before any early-out that depends on the current
        // selection or mode — a finished drag must always close into its undo
        // record even if the selection changed or play mode started mid-drag.
        if (!usingGizmo && dragActive)
        {
            finalizeDrag();
        }

        if (!manipulateSelection(camera, usingGizmo) && dragActive)
        {
            // Nothing is left to drag. Only Manipulate sees the button go up, and until then ImGuizmo counts as in use,
            // which blocks every click in the viewport. Only for a drag of this gizmo: the previews share that state.
            ImGuizmo::Enable(false);
            ImGuizmo::Enable(true);
            finalizeDrag();
        }
    }

    bool ViewPortGizmo::manipulateSelection(const editor::EditorCamera& camera, bool usingGizmo)
    {
        auto& dispatcher = events::EventDispatcher::instance();

        // Skip in play mode, sculpt mode, or if no operation selected
        if (dispatcher.query(events::editor::IsPlayModeQuery{})) return false;
        if (dispatcher.query(events::sculpt::IsSculptModeActiveQuery{})) return false;
        if (currentGizmoOp == GizmoOperation::None) return false;

        const auto selectedEntities = selection::selectedInScene();
        if (selectedEntities.empty()) return false;
        const services::EntityHandle activeEntity = selectedEntities.front();
        const bool group = selectedEntities.size() > 1;

        // Pre-Manipulate reads — pristine even on the drag's first frame.
        // The gizmo always stands at the ACTIVE entity's WORLD matrix. A group
        // applies the world-space delta to every member; a single selection
        // takes the edit back into its local transform through worldToFrame.
        services::TransformData pristine;
        glm::mat4 objectMatrix(1.0f);
        glm::mat4 worldToFrame(1.0f);
        if (group)
        {
            events::scene::GetWorldTransformQuery worldQuery;
            worldQuery.entity = activeEntity;
            auto worldOpt = dispatcher.query(worldQuery);
            if (!worldOpt.has_value()) return false;
            pristine = *worldOpt;
            objectMatrix = grouptransform::composeWorld(pristine);
        }
        else
        {
            events::scene::GetTransformQuery transformQuery;
            transformQuery.entity = activeEntity;
            auto transformOpt = dispatcher.query(transformQuery);
            if (!transformOpt.has_value()) return false;
            pristine = *transformOpt;
            const glm::mat4 localMatrix = buildTransformMatrix(pristine);
            const glm::mat4 frame = localFrame(activeEntity, localMatrix);
            worldToFrame = glm::inverse(frame);
            if (!math::isFinite(worldToFrame)) return false; // a parent is scaled to zero: no edit has a local form
            objectMatrix = frame * localMatrix;
        }
        const glm::mat4 pristineMatrix = objectMatrix;

        ImVec2 windowPos = ImGui::GetWindowPos();
        ImVec2 contentMin = ImGui::GetWindowContentRegionMin();
        ImVec2 contentMax = ImGui::GetWindowContentRegionMax();
        float vpX = windowPos.x + contentMin.x;
        float vpY = windowPos.y + contentMin.y;
        float vpW = contentMax.x - contentMin.x;
        float vpH = contentMax.y - contentMin.y;

        ImGuizmo::SetOrthographic(false);
        ImGuizmo::SetDrawlist();
        ImGuizmo::SetRect(vpX, vpY, vpW, vpH);

        // Undo Vulkan Y-flip for ImGuizmo (it expects OpenGL-style projection)
        glm::mat4 view = camera.getViewMatrix();
        glm::mat4 proj = camera.getProjectionMatrix();
        proj[1][1] *= -1.0f;

        ImGuizmo::OPERATION op;
        switch (currentGizmoOp)
        {
        case GizmoOperation::Translate: op = ImGuizmo::TRANSLATE;
            break;
        case GizmoOperation::Rotate: op = ImGuizmo::ROTATE;
            break;
        case GizmoOperation::Scale: op = ImGuizmo::SCALE;
            break;
        default: return false;
        }

        if (usingGizmo && !dragActive)
        {
            beginDrag(selectedEntities, activeEntity, pristine, pristineMatrix, group);
        }

        if (ImGuizmo::Manipulate(glm::value_ptr(view), glm::value_ptr(proj),
                                 op, currentGizmoMode, glm::value_ptr(objectMatrix)))
        {
            if (!dragActive)
            {
                // Movement on the press frame itself — capture the pristine
                // state read above before applying anything.
                beginDrag(selectedEntities, activeEntity, pristine, pristineMatrix, group);
            }

            if (group)
            {
                applyGroupDelta(objectMatrix);
            }
            else
            {
                // Only the part this operation changes: the way through the world matrix would round the others.
                const services::TransformData edited =
                    decomposeTransformMatrix(worldToFrame * objectMatrix, pristine);
                events::scene::SetTransformCommand cmd;
                cmd.entity = activeEntity;
                cmd.transform = pristine;
                if (op == ImGuizmo::TRANSLATE) cmd.transform.position = edited.position;
                else if (op == ImGuizmo::ROTATE) cmd.transform.rotation = edited.rotation;
                else cmd.transform.scale = edited.scale;
                dispatcher.execute(cmd);
            }
        }
        return true;
    }

    void ViewPortGizmo::beginDrag(const std::vector<services::EntityHandle>& selectedEntities,
                                  services::EntityHandle activeEntity,
                                  const services::TransformData& pristine,
                                  const glm::mat4& pristineMatrix,
                                  bool group)
    {
        auto& dispatcher = events::EventDispatcher::instance();

        dragActive = true;
        dragIsGroup = group;
        dragActiveEntity = activeEntity;
        dragStartWorlds.clear();

        if (!group)
        {
            dragStartLocal = pristine;
            return;
        }

        dragStartActiveWorld = pristineMatrix;

        // Only top-level members receive the delta: a selected descendant of a
        // selected ancestor already moves with it (no double transform).
        auto rootHandle = dispatcher.query(events::scene::GetRootEntityQuery{});
        auto parentOf = [&dispatcher](services::EntityHandle handle)
            -> std::optional<services::EntityHandle>
        {
            events::scene::GetEntityQuery entityQuery;
            entityQuery.entity = handle;
            auto data = dispatcher.query(entityQuery);
            if (!data.has_value()) return std::nullopt;
            return data->parent;
        };
        auto topLevel = selection::collectTopLevel(selectedEntities, parentOf, rootHandle);

        dragStartWorlds.reserve(topLevel.size());
        for (const auto& entity : topLevel)
        {
            events::scene::GetWorldTransformQuery worldQuery;
            worldQuery.entity = entity;
            auto world = dispatcher.query(worldQuery);
            if (!world.has_value()) continue; // no TransformComponent — not transformable
            dragStartWorlds.emplace_back(entity, *world);
        }
    }

    void ViewPortGizmo::applyGroupDelta(const glm::mat4& newActiveWorld)
    {
        auto deltaOpt = grouptransform::worldDelta(dragStartActiveWorld, newActiveWorld);
        if (!deltaOpt.has_value()) return;

        auto& dispatcher = events::EventDispatcher::instance();
        for (const auto& [entity, startWorld] : dragStartWorlds)
        {
            auto newWorld = grouptransform::applyWorldDelta(*deltaOpt, startWorld);
            if (!newWorld.has_value()) continue;

            events::scene::SetWorldTransformCommand cmd;
            cmd.entity = entity;
            cmd.worldTransform = *newWorld;
            dispatcher.execute(cmd);
        }
    }

    void ViewPortGizmo::finalizeDrag()
    {
        dragActive = false;
        auto& dispatcher = events::EventDispatcher::instance();

        if (!dragIsGroup)
        {
            events::scene::GetTransformQuery afterQuery;
            afterQuery.entity = dragActiveEntity;
            auto after = dispatcher.query(afterQuery);
            if (after.has_value() && !(dragStartLocal == *after))
            {
                events::undoredo::PushUndoableCommand push;
                push.command = std::make_shared<SceneEntityTransformUndoCommand>(
                    dragActiveEntity, dragStartLocal, *after, false, "Transform Entity");
                dispatcher.execute(push);
            }
            return;
        }

        std::vector<std::shared_ptr<services::IUndoableCommand>> commands;
        commands.reserve(dragStartWorlds.size());
        for (const auto& [entity, beforeWorld] : dragStartWorlds)
        {
            events::scene::GetWorldTransformQuery afterQuery;
            afterQuery.entity = entity;
            auto after = dispatcher.query(afterQuery);
            if (!after.has_value()) continue; // deleted mid-drag — nothing to record
            if (beforeWorld == *after) continue;
            commands.push_back(std::make_shared<SceneEntityTransformUndoCommand>(
                entity, beforeWorld, *after, true, "Transform Entities"));
        }
        dragStartWorlds.clear();

        if (commands.empty()) return;

        if (commands.size() == 1)
        {
            events::undoredo::PushUndoableCommand push;
            push.command = std::move(commands.front());
            dispatcher.execute(push);
            return;
        }

        // One undo/redo operation for the whole group manipulation.
        events::undoredo::BeginBatchCommand begin;
        begin.description = "Transform Entities";
        dispatcher.execute(begin);
        for (auto& command : commands)
        {
            events::undoredo::PushUndoableCommand push;
            push.command = std::move(command);
            dispatcher.execute(push);
        }
        dispatcher.execute(events::undoredo::EndBatchCommand{});
    }

    glm::mat4 ViewPortGizmo::buildTransformMatrix(const services::TransformData& transform) const
    {
        // A zero axis has no direction for ImGuizmo to turn.
        glm::vec3 scale = transform.scale;
        for (int i = 0; i < 3; ++i)
        {
            if (std::abs(scale[i]) < std::numeric_limits<float>::epsilon()) scale[i] = std::copysign(0.001f, scale[i]);
        }

        // VK-1890: not ImGuizmo's Recompose/DecomposeMatrix, whose angles are Rz * Ry * Rx.
        return math::composeMatrix(transform.position, transform.rotation, scale);
    }

    services::TransformData ViewPortGizmo::decomposeTransformMatrix(const glm::mat4& matrix,
                                                                    const services::TransformData& previous) const
    {
        const math::DecomposedTransform edited =
            math::decomposeEditedMatrix(matrix, {previous.position, previous.rotation, previous.scale});

        services::TransformData result;
        result.position = edited.position;
        result.rotation = edited.rotation;
        result.scale = edited.scale;

        return result;
    }
}
