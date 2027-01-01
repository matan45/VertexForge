#include "BehaviorTreePlayModeHandler.hpp"
#include "BehaviorTreeInitialValues.hpp"
#include "../../providers/ai/IBehaviorTreeProvider.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EntityReference.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "print/Log.hpp"
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace services
{
    namespace
    {
        std::string entityLabel(const entt::registry& registry, entt::entity entity)
        {
            if (const auto* name = registry.try_get<components::NameComponent>(entity))
                return "'" + name->name + "'";
            return "entity " + std::to_string(static_cast<uint32_t>(entity));
        }

        const behaviortree::BlackboardKeyDef* findBlackboardKey(const behaviortree::BehaviorTreeData& tree,
                                                                const std::string& key)
        {
            for (const auto& definition : tree.graph.blackboardKeys)
            {
                if (definition.name == key)
                    return &definition;
            }
            return nullptr;
        }

        // VK-1660: writes the component's per-entity blackboard start values into the runtime that just
        // attached. The tree is the expanded one the runtime ticks, so SubTree keys count. A value whose
        // key the tree lacks or whose type differs from the key's is skipped with one warning. Returns the
        // values whose entity cannot be found.
        std::vector<behaviortree::BlackboardInitialValue> applyInitialValues(
            IBehaviorTreeProvider& provider, const entt::registry& registry, entt::entity entity,
            const components::BehaviorTreeComponent& component)
        {
            std::vector<behaviortree::BlackboardInitialValue> missing;
            const EntityHandle handle = internal::toHandle(entity);
            const std::string label = entityLabel(registry, entity);
            const behaviortree::BTRuntimeState state = provider.getRuntimeState(handle);
            if (!state.tree)
            {
                vfLogWarning("[BT] {}: {} blackboard start value(s) not applied - the runtime reports no tree",
                             label, component.initialValues.size());
                return missing;
            }

            for (const auto& initial : component.initialValues)
            {
                const behaviortree::BlackboardKeyDef* key = findBlackboardKey(*state.tree, initial.key);
                if (!key)
                {
                    vfLogWarning("[BT] {}: blackboard start value '{}' skipped - tree '{}' has no such key",
                                 label, initial.key, state.treePath);
                    continue;
                }

                const behaviortree::BlackboardValueType type = initialValueType(initial.value);
                if (key->type != type)
                {
                    vfLogWarning("[BT] {}: blackboard start value '{}' skipped - it is {}, the key is {}",
                                 label, initial.key, behaviortree::blackboardValueTypeToString(type),
                                 behaviortree::blackboardValueTypeToString(key->type));
                    continue;
                }

                const std::optional<behaviortree::BlackboardValue> value =
                    resolveInitialValue(registry, entity, initial.value);
                if (value)
                    provider.setBlackboardValue(handle, initial.key, *value);
                else
                    missing.push_back(initial);
            }
            return missing;
        }

        void reportMissing(const entt::registry& registry, entt::entity entity,
                           const behaviortree::BlackboardInitialValue& initial)
        {
            const auto& ref = std::get<behaviortree::BlackboardEntityRef>(initial.value);
            vfLogWarning("[BT] {}: blackboard start value '{}' skipped - entity '{}' (UUID {}) not found",
                         entityLabel(registry, entity), initial.key, ref.name, ref.uuid);
        }
    }

    BehaviorTreePlayModeHandler::BehaviorTreePlayModeHandler(IBehaviorTreeProvider* provider)
        : provider(provider)
        , arrivals([](const entt::registry& registry, entt::entity entity)
                   { return registry.all_of<components::BehaviorTreeComponent>(entity); })
    {
    }

    BehaviorTreePlayModeHandler::~BehaviorTreePlayModeHandler()
    {
        unsubscribeFromEvents();
    }

    void BehaviorTreePlayModeHandler::subscribeToEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        editorModeChangedToken = dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& notification)
            {
                onEditorModeChanged(notification.previousMode, notification.currentMode);
            });

        entityDeletedToken = dispatcher.subscribe<::events::scene::EntityDeletedNotification>(
            [this](const ::events::scene::EntityDeletedNotification& notification)
            {
                // A node of a tree may delete the tree's own entity while it ticks, so a delete waits for update().
                // A sector unloads while no tree ticks.
                if (!notification.streamedOut)
                    entitiesGone = true;
                else if (provider && provider->hasTree(notification.entity))
                    provider->detachTree(notification.entity);
            });

        sceneClearedToken = dispatcher.subscribe<::events::scene::SceneClearedNotification>(
            [this](const ::events::scene::SceneClearedNotification&) { entitiesGone = true; });

        sectorLoadedToken = dispatcher.subscribe<::events::world::SectorLoadedNotification>(
            [this](const ::events::world::SectorLoadedNotification&) { sectorLoaded = true; });

        arrivals.subscribe();
    }

    void BehaviorTreePlayModeHandler::unsubscribeFromEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        if (editorModeChangedToken.isValid())
        {
            dispatcher.unsubscribe(editorModeChangedToken);
            editorModeChangedToken = {};
        }
        if (entityDeletedToken.isValid())
        {
            dispatcher.unsubscribe(entityDeletedToken);
            entityDeletedToken = {};
        }
        if (sceneClearedToken.isValid())
        {
            dispatcher.unsubscribe(sceneClearedToken);
            sceneClearedToken = {};
        }
        if (sectorLoadedToken.isValid())
        {
            dispatcher.unsubscribe(sectorLoadedToken);
            sectorLoadedToken = {};
        }
        arrivals.unsubscribe();
    }

    void BehaviorTreePlayModeHandler::onEditorModeChanged(EditorMode previousMode, EditorMode currentMode)
    {
        if (previousMode == EditorMode::Edit && currentMode == EditorMode::Play)
        {
            enterPlayMode();
        }
        else if (previousMode == EditorMode::Play && currentMode == EditorMode::Edit)
        {
            exitPlayMode();
        }
    }

    void BehaviorTreePlayModeHandler::enterPlayMode()
    {
        if (!provider) return;

        sectorLoaded = false;
        arrivals.begin();
        vfLogInfo("Behavior tree play mode started");
    }

    void BehaviorTreePlayModeHandler::exitPlayMode()
    {
        if (!provider) return;

        arrivals.end();
        entitiesGone = false;
        missingTargets.clear();
        provider->stopAll();

        // Also the trees that a script attached to an entity without the component.
        for (const EntityHandle handle : provider->getAttachedEntities())
        {
            provider->detachTree(handle);
        }

        auto view = scene::EntityRegistry::getRegistry().view<components::BehaviorTreeComponent>();
        for (auto entity : view)
        {
            view.get<components::BehaviorTreeComponent>(entity).isInitialized = false;
        }

        vfLogInfo("Behavior tree play mode stopped");
    }

    void BehaviorTreePlayModeHandler::update()
    {
        if (!provider) return;

        if (entitiesGone.exchange(false))
        {
            const auto& registry = scene::EntityRegistry::getRegistry();
            for (const EntityHandle handle : provider->getAttachedEntities())
            {
                if (!registry.valid(internal::fromHandle(handle)))
                    provider->detachTree(handle);
            }
        }

        attachBehaviorTrees(arrivals.take());
        if (sectorLoaded.exchange(false))
            retryMissingTargets();
    }

    void BehaviorTreePlayModeHandler::attachBehaviorTrees(const std::vector<EntityHandle>& entities)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        for (const EntityHandle handle : entities)
        {
            const entt::entity entity = internal::fromHandle(handle);
            auto& bt = registry.get<components::BehaviorTreeComponent>(entity);
            // A script may have given it a tree by now.
            if (!bt.behaviorTreeRef.isValid() || !bt.enabled || provider->hasTree(handle))
            {
                continue;
            }

            // Not the end of the frame: the entity goes without its tree.
            try
            {
                if (provider->attachTree(handle, bt.behaviorTreeRef.resolve()))
                {
                    bt.isInitialized = true;
                    if (bt.initialValues.empty())
                        continue;
                    for (auto& initial : applyInitialValues(*provider, registry, entity, bt))
                    {
                        if (scene::hasWorld(registry))
                            missingTargets.push_back({handle, std::move(initial)});
                        else
                            reportMissing(registry, entity, initial);
                    }
                }
            }
            catch (const std::exception& e)
            {
                vfLogError("[BT] {}: the behavior tree could not be started: {}", entityLabel(registry, entity),
                           e.what());
            }
        }
    }

    void BehaviorTreePlayModeHandler::retryMissingTargets()
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        std::erase_if(missingTargets, [&](MissingTarget& missing)
        {
            const entt::entity owner = internal::fromHandle(missing.owner);
            if (!registry.valid(owner) || !provider->hasTree(missing.owner))
                return true;

            const auto target = resolveInitialValue(registry, owner, missing.value.value);
            if (!target)
            {
                if (!std::exchange(missing.reported, true))
                    reportMissing(registry, owner, missing.value);
                return false;
            }

            // The script or the tree may have written it by now.
            const auto value = provider->getBlackboardValue(missing.owner, missing.value.key);
            const auto* current = std::get_if<EntityHandle>(&value);
            if (current && !current->isValid())
                provider->setBlackboardValue(missing.owner, missing.value.key, *target);
            return true;
        });
    }
}
