#include "SceneGraphSystem.hpp"
#include "EditorSandbox.hpp"
#include "HierarchyOrder.hpp"
#include "../print/Log.hpp"
#include "../components/MediaComponents.hpp"
#include "../threading/JobSystem.hpp"
#include <algorithm>

namespace scene
{
    SceneGraphSystem::SceneGraphSystem() : root{Entity("Root")}
    {
    }

    entt::entity SceneGraphSystem::addChild(Entity& parent, Entity& child) const
    {
        if (!parent.isAlive() || !child.isAlive())
        {
            vfLogError("addChild: parent or child entity is not alive.");
            return entt::null;
        }

        parent.addChildren(child);
        markTransformDirty(child);

        return child.getHandle();
    }

    void SceneGraphSystem::removeEntity(Entity& entity)
    {
        if (!entity.isAlive() || entity == root)
        {
            vfLogError("Cannot remove the root entity or an invalid entity.");
            return;
        }

        auto children = entity.getChildren();
        for (auto& child : children)
        {
            if (child.isAlive())
            {
                removeEntity(child);
            }
        }

        Entity parent = entity.getParent();
        if (parent.isAlive())
        {
            parent.removeChildren(entity);
        }

        EntityRegistry::getRegistry().destroy(entity.getHandle());
    }

    void SceneGraphSystem::clearScene()
    {
        if (!root.isValid())
        {
            vfLogError("Root entity is invalid, cannot clear scene.");
            return;
        }

        auto children = root.getChildren();
        for (auto& child : children)
        {
            removeEntity(child);
        }

        root.removeAllOptionalComponents();

        vfLogInfo("Scene cleared successfully.");
    }

    void SceneGraphSystem::moveEntity(Entity& entity, Entity& newParent) const
    {
        moveEntity(entity, newParent, -1);
    }

    bool SceneGraphSystem::moveEntity(Entity& entity, Entity& newParent, int insertIndex) const
    {
        // Both have no parent, so no cycle check stops the scene's root from going below a part of an open prefab.
        const entt::entity handle = entity.getHandle();
        if (entity == root || editorSandboxRoot(EntityRegistry::getRegistry(), handle) == handle)
        {
            vfLogError("The scene's root and the root of an open prefab or UI layer cannot be moved.");
            return false;
        }

        if (entity == newParent || isDescendant(entity, newParent))
        {
            vfLogError("Invalid entity or parent.");
            return false;
        }

        Entity oldParent = entity.getParent();

        // Removing the entity from its current slot shifts later siblings down one;
        // compensate so insertIndex still refers to the pre-move child list.
        if (insertIndex >= 0 && oldParent.isValid() && oldParent == newParent &&
            oldParent.hasComponent<components::ChildrenComponent>())
        {
            const auto& siblings = oldParent.getComponent<components::ChildrenComponent>().children;
            auto it = std::find(siblings.begin(), siblings.end(), entity.getHandle());
            if (it != siblings.end() && std::distance(siblings.begin(), it) < insertIndex)
            {
                insertIndex--;
            }
        }

        if (oldParent.isValid())
        {
            oldParent.removeChildren(entity);
        }

        newParent.addChildren(entity);

        if (insertIndex >= 0 && newParent.hasComponent<components::ChildrenComponent>())
        {
            auto& children = newParent.getComponent<components::ChildrenComponent>().children;
            children.pop_back(); // addChildren appended; re-insert at the requested slot
            size_t index = std::min(static_cast<size_t>(insertIndex), children.size());
            children.insert(children.begin() + index, entity.getHandle());
        }

        markTransformDirty(entity);
        return true;
    }

    std::vector<scene::Entity> SceneGraphSystem::findAllEntitiesByName(std::string_view name) const
    {
        std::vector<entt::entity> found;

        const auto& registry = EntityRegistry::getRegistry();
        auto view = registry.view<const components::NameComponent>();

        for (auto entityHandle : view)
        {
            const auto& entityName = view.get<const components::NameComponent>(entityHandle).name;
            if (entityName == name)
            {
                found.push_back(entityHandle);
            }
        }

        sortByHierarchy(registry, found, root.getHandle());
        return {found.begin(), found.end()};
    }

    void SceneGraphSystem::updateWorldTransforms()
    {
        if (!root.isAlive())
        {
            return;
        }
        glm::mat4 identityMatrix(1.0f);
        {
            auto& registry = EntityRegistry::getRegistry();
            auto view = registry.view<components::TransformComponent>(
                entt::exclude<components::WorldTransformComponent>);
            for (auto entity : view)
            {
                registry.emplace<components::WorldTransformComponent>(entity);
            }
        }
        // Parallelize top-level children: each subtree is independent and disjoint —
        // no entity belongs to two subtrees. Each thread reads/writes only its own subtree's
        // components (via entity handles, not registry iteration), so there is no concurrent
        // access to the same component instances. No structural registry mutations occur here
        // (emplace is done in the pre-pass above, single-threaded).
        // Note: EnTT stores components contiguously, so adjacent entities from different
        // subtrees may share cache lines (false sharing). Only parallelize when there are
        // enough children for the work to outweigh the overhead.
        auto children = root.getChildren();
        constexpr size_t PARALLEL_THRESHOLD = 4;
        if (children.size() >= PARALLEL_THRESHOLD)
        {
            std::vector<std::future<void>> futures;
            futures.reserve(children.size());

            for (auto& child : children)
            {
                if (child.isAlive())
                {
                    futures.push_back(threading::JobSystem::instance().submit(
                        [this, child, identityMatrix]() mutable
                        {
                            updateChildWorldTransforms(child, identityMatrix);
                        }, threading::JobPriority::HIGH
                    ));
                }
            }

            for (auto& f : futures)
            {
                f.get();
            }
        }
        else
        {
            updateChildWorldTransforms(root, identityMatrix);
        }

        // An open prefab or UI layer is not below the scene's root. Its inspector, gizmo and sockets read world
        // transforms too.
        auto& registry = EntityRegistry::getRegistry();
        const auto updateSandboxes = [&](const auto& roots)
        {
            for (const entt::entity handle : roots)
            {
                Entity sandbox(handle);
                updateChildWorldTransforms(sandbox, identityMatrix);
            }
        };
        updateSandboxes(registry.view<components::PreviewSandboxTagComponent>(entt::exclude<components::ParentComponent>));
        updateSandboxes(registry.view<components::UIPreviewTagComponent>(entt::exclude<components::ParentComponent>));
    }

    void SceneGraphSystem::updateCamera() const
    {
        auto view = EntityRegistry::getRegistry().view<components::CameraComponent, components::TransformComponent>();

        for (auto entityHandle : view)
        {
            auto entity = Entity(entityHandle);
            auto& camera = entity.getComponent<components::CameraComponent>();

            // VK-1416: when a script owns this camera's view matrix (viewMatrixOverride), do not
            // recompute it from the transform — this runs every frame for all cameras and would
            // otherwise clobber a script-set lookAt / setViewMatrix on both primary and RTT cameras.
            if (camera.viewMatrixOverride)
                continue;

            const auto& transform = entity.getComponent<components::TransformComponent>();
            if (entity.hasComponent<components::WorldTransformComponent>())
            {
                // World-space eye position with the LOCAL Euler rotation: inverting the world matrix
                // (or decomposing it to Euler) bakes in the object X·Y·Z order / extractEulerAngleXYZ
                // yaw singularity, flipping a yawing fixed-pitch camera to the sky past ±90° (VK-1350).
                const auto& worldTransform = entity.getComponent<components::WorldTransformComponent>();
                camera.updateViewMatrixFromWorldEye(worldTransform.worldMatrix, transform);
            }
            else
            {
                camera.updateViewMatrix(transform.position, transform.rotation);
            }
        }
    }

    void SceneGraphSystem::markTransformDirty(Entity& entity) const
    {
        if (!entity.isAlive()) return;
        if (entity.hasComponent<components::TransformComponent>())
        {
            entity.getComponent<components::TransformComponent>().isDirty = true;
        }
        for (auto& child : entity.getChildren())
        {
            if (child.isAlive())
            {
                markTransformDirty(child);
            }
        }
    }

    void SceneGraphSystem::updateChildWorldTransforms(Entity& entity, const glm::mat4& parentWorldTransform, bool parentDirty)
    {
        if (!entity.isAlive())
        {
            return;
        }
        if (!entity.hasComponent<components::TransformComponent>())
        {
            return;
        }

        // Skip entities whose transform is driven by the socket attachment system
        if (entity.hasComponent<components::SocketAttachmentComponent>())
        {
            const auto& attachment = entity.getComponent<components::SocketAttachmentComponent>();
            if (attachment.isActive && attachment.parentEntity != entt::null)
            {
                // WorldTransformComponent is guaranteed by the pre-pass
                glm::mat4 worldMatrix = entity.getComponent<components::WorldTransformComponent>().worldMatrix;
                for (auto& child : entity.getChildren())
                {
                    if (child.isAlive())
                    {
                        updateChildWorldTransforms(child, worldMatrix, false);
                    }
                }
                return;
            }
        }

        auto& transform = entity.getComponent<components::TransformComponent>();
        // WorldTransformComponent is guaranteed by the pre-pass in updateWorldTransforms()
        auto& worldTransform = entity.getComponent<components::WorldTransformComponent>();
        glm::mat4 worldMatrix;

        bool dirty = transform.isDirty || parentDirty;

        if (dirty)
        {
            worldMatrix = parentWorldTransform * transform.getMatrix();
            worldTransform.worldMatrix = worldMatrix;
            transform.isDirty = false;
        }
        else
        {
            worldMatrix = worldTransform.worldMatrix;
        }

        for (auto& child : entity.getChildren())
        {
            if (child.isAlive())
            {
                updateChildWorldTransforms(child, worldMatrix, dirty);
            }
        }
    }

    bool SceneGraphSystem::isDescendant(scene::Entity& parent, scene::Entity& child) const
    {
        if (!parent.isValid() || !child.isValid())
        {
            return false;
        }

        for (auto& childEntity : parent.getChildren())
        {
            if (childEntity == child || isDescendant(childEntity, child))
            {
                return true;
            }
        }

        return false;
    }
}
