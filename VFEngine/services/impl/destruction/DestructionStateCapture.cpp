#include "DestructionServiceImpl.hpp"
#include "DamagePropagationManager.hpp"
#include "DestructionHelpers.hpp"
#include <components/Components.hpp>
#include <scene/EditorSandbox.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/HierarchyMatrix.hpp>
#include <algorithm>

namespace services
{
    using namespace services::destruction_internal;

    namespace
    {
        std::string nameOf(const entt::registry& registry, entt::entity entity)
        {
            const auto* name = registry.try_get<components::NameComponent>(entity);
            return name ? name->name : std::string();
        }

        std::string knownName(const std::unordered_map<uint64_t, std::string>& names, uint64_t id)
        {
            const auto it = names.find(id);
            return it != names.end() ? it->second : std::string();
        }
    }

    DestructionStateData DestructionServiceImpl::captureState(bool includeDestructibles, bool includeFragments) const
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        const DebrisConfig& debris = debrisManager->getConfig();

        DestructionStateData state;
        state.frame = frameNumber;
        state.cameraPosition = cameraPosition;
        state.budgets.maxActiveFragments = debris.maxActiveFragments;
        state.budgets.maxSpawnsPerFrame = debris.maxSpawnsPerFrame;
        state.budgets.maxQueuedSpawns = debris.maxSpawnQueueSize;
        state.budgets.maxPooledFragments = DebrisManager::maxPooledFragments;
        state.budgets.maxFragmentsPerEntity = maxFragmentsPerEntity;
        state.budgets.maxQueuedExplosions = propagationManager->getConfig().maxQueuedExplosions;
        state.budgets.fadeOutSeconds = debris.fadeOutDuration;
        state.pooled = debrisManager->getPooledCount();
        state.droppedSpawns = debrisManager->getDroppedSpawns();
        state.queuedExplosions = propagationManager->queuedExplosions();
        state.queuedPropagations = propagationManager->queuedPropagations();

        const auto& pending = debrisManager->getPendingSpawns();
        state.spawnQueueLength = static_cast<uint32_t>(pending.size());
        for (const FragmentSpawnRequest& request : pending)
        {
            auto it = std::find_if(state.queuedSources.begin(), state.queuedSources.end(),
                                   [&request](const QueuedSourceState& queued)
                                   { return queued.sourceEntityId == request.sourceEntityId; });
            if (it == state.queuedSources.end())
            {
                QueuedSourceState queued;
                queued.sourceEntityId = request.sourceEntityId;
                queued.sourceName = knownName(sourceNames, request.sourceEntityId);
                it = state.queuedSources.insert(state.queuedSources.end(), std::move(queued));
            }
            ++it->queued;
        }

        if (includeDestructibles)
        {
            auto view = registry.view<const components::DestructibleComponent>();
            for (const entt::entity entity : view)
            {
                if (scene::isInEditorSandbox(registry, entity))
                    continue;
                const auto& destructible = view.get<const components::DestructibleComponent>(entity);
                DestructibleState entry;
                entry.entity = toHandle(entity);
                entry.name = nameOf(registry, entity);
                entry.currentHealth = destructible.currentHealth;
                entry.maxHealth = destructible.maxHealth;
                entry.destructionThreshold = destructible.destructionThreshold;
                entry.isDestroyed = destructible.isDestroyed;
                entry.fractureAssetRef = destructible.fractureAssetRef;
                entry.maxFragments = destructible.maxFragments;
                state.destructibles.push_back(std::move(entry));
            }
        }

        if (includeFragments)
        {
            auto view = registry.view<const components::FragmentComponent>();
            for (const entt::entity entity : view)
            {
                const auto& fragment = view.get<const components::FragmentComponent>(entity);
                FragmentStateInfo entry;
                entry.entity = toHandle(entity);
                entry.name = nameOf(registry, entity);
                entry.sourceEntityId = fragment.sourceEntityId;
                entry.sourceName = knownName(sourceNames, fragment.sourceEntityId);
                entry.fragmentIndex = fragment.fragmentIndex;
                entry.state = fragment.state;
                if (const auto* mesh = registry.try_get<components::MeshComponent>(entity))
                {
                    entry.meshRef = mesh->meshRef;
                    entry.submeshIndex = mesh->submeshIndex;
                }
                if (const auto* material = registry.try_get<components::MaterialComponent>(entity))
                    entry.materialRef = material->defaultMaterialRef;
                entry.spawnFrame = fragment.spawnFrame;
                entry.elapsed = fragment.elapsed;
                entry.sleepTime = fragment.sleepTime;
                entry.lifetime = fragment.lifetime;
                entry.fadeProgress = fragment.fadeProgress;
                entry.distanceToCamera = fragment.distanceToCamera;
                entry.position = scene::composeWorldPosition(registry, entity);
                state.fragments.push_back(std::move(entry));
            }
        }
        return state;
    }
}
