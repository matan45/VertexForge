#include "HierarchyService.hpp"
#include "../SceneSubtreeUtils.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityReference.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "components/ComponentClone.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../data/ScriptTypes.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/project/SceneEvents.hpp"
#include "../../events/scripting/ScriptingEvents.hpp"
#include <functional>

namespace services
{
    HierarchyService::HierarchyService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph)
        : sceneGraph(sceneGraph)
    {
    }

    void HierarchyService::registerEventHandlers(events::EventDispatcher& dispatcher)
    {
        dispatcher.registerCommandHandler<events::scene::CreateEntityCommand>(
            [this](const events::scene::CreateEntityCommand& cmd)
            {
                return createEntity(cmd.name, cmd.parent);
            });

        dispatcher.registerCommandHandler<events::scene::DeleteEntityCommand>(
            [this](const events::scene::DeleteEntityCommand& cmd)
            {
                return deleteEntity(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::scene::DuplicateEntityCommand>(
            [this](const events::scene::DuplicateEntityCommand& cmd)
            {
                return duplicateEntity(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::scene::DuplicateEntitiesCommand>(
            [this](const events::scene::DuplicateEntitiesCommand& cmd)
            {
                return duplicateEntities(cmd.entities);
            });

        dispatcher.registerCommandHandler<events::scene::ReparentEntityCommand>(
            [this](const events::scene::ReparentEntityCommand& cmd)
            {
                return reparentEntity(cmd.entity, cmd.newParent);
            });

        dispatcher.registerCommandHandler<events::scene::ReorderEntityCommand>(
            [this](const events::scene::ReorderEntityCommand& cmd)
            {
                return moveEntity(cmd.entity, cmd.newParent, cmd.insertIndex);
            });
    }

    void HierarchyService::collectEntityAndDescendants(scene::Entity& entity, std::vector<EntityHandle>& outHandles) const
    {
        outHandles.push_back(internal::toHandle(entity.getHandle()));
        for (auto& child : entity.getChildren())
        {
            collectEntityAndDescendants(child, outHandles);
        }
    }

    EntityHandle HierarchyService::createEntity(const std::string& name, std::optional<EntityHandle> parent)
    {
        scene::Entity newEntity(name);

        if (parent.has_value() && parent->isValid())
        {
            auto parentEntt = internal::fromHandle(*parent);
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.valid(parentEntt))
            {
                scene::Entity parentEntity(parentEntt);
                sceneGraph->addChild(parentEntity, newEntity);
            }
            else
            {
                // Parent was destroyed, fall back to root
                sceneGraph->addChild(sceneGraph->GetRoot(), newEntity);
            }
        }
        else
        {
            sceneGraph->addChild(sceneGraph->GetRoot(), newEntity);
        }

        auto handle = internal::toHandle(newEntity.getHandle());

        events::scene::EntityCreatedNotification notification;
        notification.entity = handle;
        notification.name = name;
        notification.parent = parent;
        events::EventDispatcher::instance().publish(notification);

        return handle;
    }

    bool HierarchyService::deleteEntity(EntityHandle entity, bool deleteChildren)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry))
        {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        // Before a script is detached or a subscriber is told: removeEntity refuses the root only after both.
        if (sceneEntity == sceneGraph->GetRoot())
        {
            vfLogWarning("Cannot delete the scene's root entity");
            return false;
        }

        std::vector<EntityHandle> entitiesToDelete;
        collectEntityAndDescendants(sceneEntity, entitiesToDelete);

        auto& dispatcher = events::EventDispatcher::instance();
        // An onDestroy may delete the entity, move others out of it, or move some into it that have scripts as well.
        constexpr int maxPasses = 32;
        for (int pass = 1; internal::detachScripts(entitiesToDelete); ++pass)
        {
            if (!sceneEntity.isAlive())
            {
                return true;
            }
            entitiesToDelete.clear();
            collectEntityAndDescendants(sceneEntity, entitiesToDelete);
            if (pass == maxPasses)
            {
                vfLogError("Delete entity: every onDestroy brings another script into '{}'. The last ones end without "
                           "onDestroy.", sceneEntity.getName());
                break;
            }
        }

        // Prune the deleted subtree from the global selection (multi-select aware)
        auto currentSelection = dispatcher.query(events::scene::GetSelectedEntitiesQuery{});
        if (!currentSelection.empty())
        {
            auto isDeleted = [&entitiesToDelete](const EntityHandle& selected)
            {
                for (const auto& handle : entitiesToDelete)
                {
                    if (handle.id == selected.id) return true;
                }
                return false;
            };

            std::vector<EntityHandle> remaining;
            remaining.reserve(currentSelection.size());
            for (const auto& selected : currentSelection)
            {
                if (!isDeleted(selected))
                {
                    remaining.push_back(selected);
                }
            }

            if (remaining.size() != currentSelection.size())
            {
                events::scene::SelectEntitiesCommand updateCmd;
                updateCmd.entities = std::move(remaining);
                dispatcher.execute(updateCmd);
            }
        }

        // Publish before removeEntity so subscribers can still read components.
        // Publish for every entity in the subtree (not just the root) so that
        // asset lifecycle and other listeners can release per-entity resources.
        for (const auto& handle : entitiesToDelete)
        {
            auto enttEntity = internal::fromHandle(handle);
            if (registry.valid(enttEntity))
            {
                events::scene::EntityDeletedNotification notification;
                notification.entity = handle;
                dispatcher.publish(notification);
            }
        }

        sceneGraph->removeEntity(sceneEntity);

        return true;
    }

    EntityHandle HierarchyService::duplicateEntity(EntityHandle entity)
    {
        const std::vector<EntityHandle> copies = duplicateEntities({entity});
        return copies.empty() ? EntityHandle::invalid() : copies.front();
    }

    std::vector<EntityHandle> HierarchyService::duplicateEntities(const std::vector<EntityHandle>& entities)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = events::EventDispatcher::instance();

        std::vector<entt::entity> created;
        scene::CopiedEntities copies;
        std::vector<events::scripting::AttachScriptCommand> scripts;

        std::function<EntityHandle(scene::Entity&, const std::string&, std::optional<EntityHandle>)> duplicateRecursive =
            [&](scene::Entity& orig, const std::string& newName, std::optional<EntityHandle> parentHandle) -> EntityHandle
        {
            auto newHandle = createEntity(newName, parentHandle);
            scene::Entity newEntity(internal::fromHandle(newHandle));
            created.push_back(newEntity.getHandle());
            if (const uint64_t originalId = scene::uuidOf(registry, orig.getHandle()); originalId != 0)
            {
                copies[originalId] = newEntity.getHandle();
            }

            if (orig.hasComponent<components::TransformComponent>())
            {
                auto& origTransform = orig.getComponent<components::TransformComponent>();
                auto& newTransform = newEntity.getComponent<components::TransformComponent>();
                newTransform.position = origTransform.position;
                newTransform.rotation = origTransform.rotation;
                newTransform.scale = origTransform.scale;
                newTransform.isStatic = origTransform.isStatic;
                newTransform.isDirty = true;
            }

            // Deep-copy every optional component (UI + non-UI), resetting runtime-only state.
            // Picks up new components automatically via components::OptionalComponents.
            // ScriptComponent is excluded here and reattached below so script instances spawn.
            components::cloneOptionalComponents(orig, newEntity);

            // Balance the per-entity releaseEntityAssets() that fires on delete —
            // the clone holds its own refs to the same mesh/material/audio assets.
            resource::acquireEntityAssets(newEntity, resource::AssetLifecycleManager::instance());

            // MeshComponent registration side-effect: notify so the duplicate registers with the
            // GPU-driven renderer (the component data itself was already copied above).
            if (newEntity.hasComponent<components::MeshComponent>())
            {
                auto& newMesh = newEntity.getComponent<components::MeshComponent>();
                if (newMesh.meshRef.isValid())
                {
                    events::scene::MeshDataChangedNotification meshNotif;
                    meshNotif.entity = newHandle;
                    meshNotif.meshPath = newMesh.meshRef.resolve();
                    meshNotif.animatorPath = newMesh.animatorRef.resolve();
                    dispatcher.publish(meshNotif);
                }
            }

            // ScriptComponent: reattach via the scripting system (instantiates runtime script
            // instances) rather than value-copying the component. Later: a script that starts at
            // once finds its whole group, linked.
            if (orig.hasComponent<components::ScriptComponent>())
            {
                auto& origScripts = orig.getComponent<components::ScriptComponent>();
                for (const auto& entry : origScripts.scripts)
                {
                    events::scripting::AttachScriptCommand cmd;
                    cmd.entity = newHandle;
                    cmd.data.scriptPath = entry.scriptRef.resolve();
                    cmd.data.enabled = entry.enabled;
                    // Every authored field must be carried, or duplicating an entity silently
                    // resets it. Runtime state (started/instanceId/tick accumulator) is
                    // deliberately NOT copied — the new entity gets its own script instance.
                    cmd.data.inputPriority = entry.inputPriority;
                    cmd.data.updateInterval = entry.updateInterval;
                    cmd.data.tickSignificance = entry.tickSignificance;
                    cmd.data.pinFullRate = entry.pinFullRate;
                    scripts.push_back(std::move(cmd));
                }
            }

            // The children keep their names: components find a child by its name (UITooltipComponent::panelChildName).
            for (auto& child : orig.getChildren())
            {
                duplicateRecursive(child, child.getName(), newHandle);
            }

            return newHandle;
        };

        std::vector<events::scene::EntityDuplicatedNotification> duplicated;
        for (const EntityHandle entity : entities)
        {
            if (!internal::isValidHandle(entity, registry))
            {
                continue;
            }

            scene::Entity original(internal::fromHandle(entity));
            if (original.getHandle() == sceneGraph->GetRoot().getHandle())
            {
                vfLogWarning("Cannot duplicate root entity");
                continue;
            }

            std::optional<EntityHandle> parent;
            if (original.hasComponent<components::ParentComponent>())
            {
                parent = internal::toHandle(original.getComponent<components::ParentComponent>().parent);
            }

            events::scene::EntityDuplicatedNotification notification;
            notification.originalEntity = entity;
            notification.duplicatedEntity = duplicateRecursive(original, original.getName() + " (Copy)", parent);
            duplicated.push_back(notification);
        }

        scene::relinkCopies(registry, created, copies);

        for (const auto& script : scripts)
        {
            dispatcher.execute(script);
        }

        std::vector<EntityHandle> newRoots;
        newRoots.reserve(duplicated.size());
        for (const auto& notification : duplicated)
        {
            newRoots.push_back(notification.duplicatedEntity);
            dispatcher.publish(notification);
        }
        return newRoots;
    }

    bool HierarchyService::reparentEntity(EntityHandle entity, EntityHandle newParent)
    {
        return moveEntity(entity, newParent, -1);
    }

    bool HierarchyService::moveEntity(EntityHandle entity, EntityHandle targetParent, int insertIndex)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry) ||
            !internal::isValidHandle(targetParent, registry))
        {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        scene::Entity newParentEntity(internal::fromHandle(targetParent));

        std::optional<EntityHandle> oldParent;
        if (sceneEntity.hasComponent<components::ParentComponent>())
        {
            oldParent = internal::toHandle(sceneEntity.getComponent<components::ParentComponent>().parent);
        }

        if (!sceneGraph->moveEntity(sceneEntity, newParentEntity, insertIndex))
        {
            return false;
        }

        events::scene::EntityReparentedNotification notification;
        notification.entity = entity;
        notification.oldParent = oldParent;
        notification.newParent = targetParent;
        events::EventDispatcher::instance().publish(notification);

        return true;
    }

    EntityHandle HierarchyService::getRoot() const
    {
        return internal::toHandle(sceneGraph->GetRoot().getHandle());
    }

    std::vector<EntityHandle> HierarchyService::getChildren(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<EntityHandle> children;

        if (!internal::isValidHandle(entity, registry))
        {
            return children;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        if (!sceneEntity.hasComponent<components::ChildrenComponent>())
        {
            return children;
        }

        auto& childrenComp = sceneEntity.getComponent<components::ChildrenComponent>();
        for (auto child : childrenComp.children)
        {
            children.push_back(internal::toHandle(child));
        }

        return children;
    }
}
