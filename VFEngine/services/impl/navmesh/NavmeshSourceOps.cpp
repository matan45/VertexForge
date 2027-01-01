#include "NavmeshServiceImpl.hpp"
#include "../navigation/ObstaclePlacement.hpp"
#include "../../data/EntityConversion.hpp"
#include "components/Components.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"

// How links, area volumes and obstacles reach a navmesh that is already baked (VK-1969): what a bake reads of them is
// compared every frame, and the tiles below a change are built again.
namespace services
{
    namespace
    {
        // Detour keeps a link in the tile of its start.
        NavmeshFootprint footprintOf(const components::OffMeshLinkComponent& link, const glm::vec3& entityPosition)
        {
            NavmeshFootprint footprint;
            footprint.position = entityPosition + link.startOffset;
            footprint.axes[0] = link.endOffset - link.startOffset;
            footprint.area = {footprint.position, footprint.position};
            footprint.radius = link.radius;
            footprint.kind = static_cast<uint32_t>(link.polyFlags) | static_cast<uint32_t>(link.areaType) << 16 |
                             static_cast<uint32_t>(link.linkType) << 24 | static_cast<uint32_t>(link.direction) << 28;
            return footprint;
        }

        NavmeshFootprint footprintOf(const components::NavmeshModifierVolumeComponent& volume,
                                     const glm::vec3& entityPosition)
        {
            const glm::vec3 half = (volume.shape == components::NavmeshModifierVolumeShape::Box)
                ? volume.size * 0.5f
                : glm::vec3(volume.size.x, volume.size.y * 0.5f, volume.size.x);

            NavmeshFootprint footprint;
            footprint.position = entityPosition + volume.offset;
            footprint.axes[0] = half;
            footprint.area = {footprint.position - half, footprint.position + half};
            footprint.kind = static_cast<uint32_t>(volume.shape) | static_cast<uint32_t>(volume.areaType) << 8;
            return footprint;
        }

        NavmeshFootprint footprintOf(const components::NavmeshObstacleComponent& obstacle, const glm::mat4& entityMatrix)
        {
            const ObstaclePlacement placement = placeObstacle(entityMatrix, obstacle);

            NavmeshFootprint footprint;
            footprint.position = placement.center;
            footprint.axes = placement.axes;
            footprint.area = {placement.center - placement.half, placement.center + placement.half};
            footprint.tolerance = obstacle.movementThreshold;
            footprint.authoredSize = obstacle.size;
            footprint.authoredOffset = obstacle.offset;
            footprint.kind = static_cast<uint32_t>(obstacle.shape);
            return footprint;
        }
    }

    std::vector<NavmeshArea> NavmeshServiceImpl::collectSourceChanges()
    {
        std::vector<NavmeshArea> changed;
        auto& registry = scene::EntityRegistry::getRegistry();

        const auto wasAdded = [&](entt::entity entity)
        {
            // A paste and a prefab name only their root.
            while (!addedSources.empty() && registry.valid(entity))
            {
                if (addedSources.contains(static_cast<uint64_t>(entity)))
                    return true;
                const auto* parent = registry.try_get<components::ParentComponent>(entity);
                if (!parent)
                    return false;
                entity = parent->parent;
            }
            return false;
        };
        // An entity that still lives lost its component to an edit: a scene or a sector goes with whole entities.
        const auto wasRemoved = [&](uint64_t id)
        {
            return deletedSources.contains(id) || registry.valid(static_cast<entt::entity>(id));
        };

        const auto links = registry.view<components::OffMeshLinkComponent, components::TransformComponent>();
        for (const auto entity : links)
        {
            std::optional<NavmeshFootprint> footprint;
            if (scene::isActiveInScene(registry, entity))
                footprint = footprintOf(links.get<components::OffMeshLinkComponent>(entity),
                                        scene::composeWorldPosition(registry, entity));
            linkTracker.observe(static_cast<uint64_t>(entity), footprint, wasAdded(entity), changed);
        }
        linkTracker.endPass(wasRemoved, changed);

        const auto volumes = registry.view<components::NavmeshModifierVolumeComponent, components::TransformComponent>();
        for (const auto entity : volumes)
        {
            std::optional<NavmeshFootprint> footprint;
            if (scene::isActiveInScene(registry, entity))
                footprint = footprintOf(volumes.get<components::NavmeshModifierVolumeComponent>(entity),
                                        scene::composeWorldPosition(registry, entity));
            volumeTracker.observe(static_cast<uint64_t>(entity), footprint, wasAdded(entity), changed);
        }
        volumeTracker.endPass(wasRemoved, changed);

        const auto obstacles = registry.view<components::NavmeshObstacleComponent, components::TransformComponent>();
        for (const auto entity : obstacles)
        {
            const auto& obstacle = obstacles.get<components::NavmeshObstacleComponent>(entity);
            std::optional<NavmeshFootprint> footprint;
            if (obstacle.enabled && obstacle.mode == components::NavmeshObstacleMode::Carve &&
                scene::isActiveInScene(registry, entity))
                footprint = footprintOf(obstacle, scene::composeWorldMatrix(registry, entity));
            obstacleTracker.observe(static_cast<uint64_t>(entity), footprint, wasAdded(entity), changed);
        }
        obstacleTracker.endPass(wasRemoved, changed);

        addedSources.clear();
        deletedSources.clear();
        return changed;
    }

    void NavmeshServiceImpl::trackSources()
    {
        // A scene bake has collected its sources. What changed since then is found when it ends.
        if (bakeFuture.valid())
            return;

        if (!navmeshProvider->hasNavmesh() && !tileManager.isWorldBakeRunning())
        {
            forgetSources();
            return;
        }

        for (const NavmeshArea& area : collectSourceChanges())
            tileManager.markAreaDirty(area.min, area.max);
    }

    void NavmeshServiceImpl::forgetSources()
    {
        linkTracker.clear();
        volumeTracker.clear();
        obstacleTracker.clear();
        addedSources.clear();
        deletedSources.clear();
    }

    void NavmeshServiceImpl::setObstacleActive(EntityHandle entity, bool active)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity target = internal::fromHandle(entity);
        auto* obstacle = registry.valid(target) ? registry.try_get<components::NavmeshObstacleComponent>(target) : nullptr;
        if (!obstacle || obstacle->enabled == active)
            return;

        obstacle->enabled = active;
        // Carves also when it was switched off and on again within one frame.
        if (active)
            addedSources.insert(static_cast<uint64_t>(target));
    }

    // === Crowd agents of AvoidanceOnly obstacles ===

    void NavmeshServiceImpl::trackObstacleAgents()
    {
        // A scene bake is re-creating the crowd on a worker (VK-1660): an agent added now would land in the old crowd and
        // keep a stale index. startSceneBake released them; they get new ones on the first pass after the bake.
        if (!navmeshProvider->hasNavmesh() || bakeFuture.valid())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        const auto view = registry.view<components::NavmeshObstacleComponent, components::TransformComponent>();
        std::unordered_set<uint64_t> avoided;

        for (const auto entity : view)
        {
            auto& obstacle = view.get<components::NavmeshObstacleComponent>(entity);
            if (!obstacle.enabled || obstacle.mode != components::NavmeshObstacleMode::AvoidanceOnly ||
                !scene::isActiveInScene(registry, entity))
                continue;

            const auto id = static_cast<uint64_t>(entity);
            avoided.insert(id);

            const glm::vec3 position = placeObstacle(scene::composeWorldMatrix(registry, entity), obstacle).center;
            const float radius = (obstacle.shape == components::NavmeshObstacleShape::Box)
                ? glm::max(obstacle.size.x, obstacle.size.z) * 0.5f
                : obstacle.size.x;
            const float height = obstacle.size.y;

            const auto [it, firstSeen] = obstacleAgents.try_emplace(id);
            ObstacleAgent& agent = it->second;
            if (!firstSeen && agent.radius == radius && agent.height == height &&
                glm::distance(agent.position, position) <= obstacle.movementThreshold)
                continue;

            releaseObstacleAgent(agent);
            agent.position = position;
            agent.radius = radius;
            agent.height = height;
            agent.agentIndex = navmeshProvider->addCrowdAgent(position, radius, height, 0.0f, 0.0f);
            obstacle.phantomAgentIndex = agent.agentIndex;
            obstacle.isRegistered = true;
        }

        std::erase_if(obstacleAgents, [&](auto& item)
        {
            auto& [id, agent] = item;
            if (avoided.contains(id))
                return false;

            releaseObstacleAgent(agent);
            const auto entity = static_cast<entt::entity>(id);
            auto* obstacle = registry.valid(entity) ? registry.try_get<components::NavmeshObstacleComponent>(entity)
                                                    : nullptr;
            if (obstacle)
            {
                obstacle->phantomAgentIndex = -1;
                obstacle->isRegistered = false;
            }
            return true;
        });
    }

    void NavmeshServiceImpl::releaseObstacleAgent(ObstacleAgent& agent)
    {
        if (agent.agentIndex >= 0)
            navmeshProvider->removeCrowdAgent(agent.agentIndex);
        agent.agentIndex = -1;
    }

    void NavmeshServiceImpl::cleanupPhantomAgents()
    {
        // The next crowd gives the same indices to other agents, so none may stay behind here.
        for (auto& [id, agent] : obstacleAgents)
            releaseObstacleAgent(agent);
        obstacleAgents.clear();

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshObstacleComponent>();
        for (auto entity : view)
        {
            auto& obstacle = view.get<components::NavmeshObstacleComponent>(entity);
            obstacle.phantomAgentIndex = -1;
            obstacle.isRegistered = false;
        }
    }
}
