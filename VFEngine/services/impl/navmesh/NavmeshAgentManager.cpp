#include "NavmeshAgentManager.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/navmesh/NavmeshEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "navigation/CorridorFollow.hpp"
#include "navigation/RootMotionSpeed.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace services
{
    namespace
    {
        navigation::CrowdAgentConfig crowdConfigOf(const components::NavmeshAgentComponent& agent)
        {
            navigation::CrowdAgentConfig config;
            config.radius = agent.radius;
            config.height = agent.height;
            config.maxSpeed = agent.maxSpeed;
            config.maxAcceleration = agent.maxAcceleration;
            config.avoidanceQuality = std::min<uint8_t>(agent.avoidanceQuality, 3);
            return config;
        }

        bool isUsableAgentData(const NavmeshAgentData& data)
        {
            const float values[] = {data.radius, data.height, data.baseOffset, data.maxSpeed, data.maxAcceleration,
                                    data.turnSpeed, data.stoppingDistance, data.rootMotionSpeedScale};
            for (float value : values)
            {
                if (!std::isfinite(value))
                    return false;
            }
            return data.radius > 0.0f && data.height > 0.0f && data.maxSpeed >= 0.0f &&
                   data.maxAcceleration >= 0.0f && data.turnSpeed >= 0.0f && data.stoppingDistance >= 0.0f &&
                   data.rootMotionSpeedScale >= 0.0f && data.avoidanceQuality >= 0 && data.avoidanceQuality <= 3;
        }
    }

    NavmeshAgentManager::NavmeshAgentManager(INavmeshProvider* provider, TileCoordFunc worldToTileCoordFunc,
                                             TileVersionFunc tileVersionFunc)
        : navmeshProvider(provider),
          worldToTileCoord(std::move(worldToTileCoordFunc)),
          tileVersion(std::move(tileVersionFunc))
    {
    }

    bool NavmeshAgentManager::resolveDestination(const glm::vec3& target, glm::vec3& snapped) const
    {
        snapped = target;
        if (navmeshProvider->isPointOnNavmesh(target, SNAP_ON_MESH_TOLERANCE))
            return true;

        for (float r : SNAP_SEARCH_RADII)
        {
            glm::vec3 candidate = navmeshProvider->getClosestPoint(target, r);
            if (navmeshProvider->isPointOnNavmesh(candidate, SNAP_ON_MESH_TOLERANCE))
            {
                snapped = candidate;
                return true;
            }
        }

        return false;
    }

    int NavmeshAgentManager::ensureAgentRegistered(EntityHandle entity)
    {
        auto it = entityToAgentIndex.find(entity.id);
        if (it != entityToAgentIndex.end())
            return it->second;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        if (!registry.valid(enttEntity) ||
            !registry.all_of<components::NavmeshAgentComponent>(enttEntity))
        {
            return -1;
        }

        addAgent(entity);
        it = entityToAgentIndex.find(entity.id);
        if (it == entityToAgentIndex.end())
            return -1;

        return it->second;
    }

    int NavmeshAgentManager::addCrowdAgentFor(const glm::vec3& position, const components::NavmeshAgentComponent& agent)
    {
        int agentIdx = navmeshProvider->addCrowdAgent(position, agent.radius, agent.height, agent.maxSpeed,
                                                      agent.maxAcceleration);
        if (agentIdx >= 0)
            navmeshProvider->updateCrowdAgentConfig(agentIdx, crowdConfigOf(agent)); // avoidance preset
        return agentIdx;
    }

    void NavmeshAgentManager::addAgent(EntityHandle entity)
    {
        if (entityToAgentIndex.count(entity.id))
        {
            return;
        }

        // A scene bake is re-creating the crowd: an index taken now would point into the old one.
        if (rebuildingCrowd)
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        if (!registry.valid(enttEntity))
        {
            return;
        }

        glm::vec3 position{0.0f};
        if (registry.all_of<components::TransformComponent>(enttEntity))
        {
            position = registry.get<components::TransformComponent>(enttEntity).position;
        }

        int agentIdx = -1;
        if (registry.all_of<components::NavmeshAgentComponent>(enttEntity))
        {
            const auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
            // The crowd walks the navmesh surface; the entity's pivot sits baseOffset above it.
            position.y -= agent.baseOffset;
            agentIdx = addCrowdAgentFor(position, agent);
        }
        else
        {
            agentIdx = navmeshProvider->addCrowdAgent(position, 0.3f, 2.0f, 3.5f, 8.0f);
        }

        if (agentIdx >= 0)
        {
            entityToAgentIndex[entity.id] = agentIdx;

            if (registry.all_of<components::NavmeshAgentComponent>(enttEntity))
            {
                auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
                agent.isActive = true;
                agent.crowdAgentIndex = agentIdx;
            }

            // A moving agent must render as dynamic: a static mesh keeps its baked culling bounds and its
            // cached static shadow while it walks away (same as DebrisManager fragments).
            if (registry.all_of<components::TransformComponent>(enttEntity) &&
                registry.get<components::TransformComponent>(enttEntity).isStatic)
            {
                ::events::scene::SetEntityStaticCommand staticCmd;
                staticCmd.entity = entity;
                staticCmd.isStatic = false;
                try
                {
                    ::events::EventDispatcher::instance().execute(staticCmd);
                }
                catch (const std::exception& e)
                {
                    vfLogDebug("NavmeshAgentManager: could not mark agent {} dynamic: {}", entity.id, e.what());
                }
            }
        }
    }

    void NavmeshAgentManager::removeAgent(EntityHandle entity)
    {
        removeEntityFromGroup(entity.id);
        deferredDestinations.erase(entity.id);
        pendingStops.erase(entity.id);

        auto it = entityToAgentIndex.find(entity.id);
        if (it != entityToAgentIndex.end())
        {
            navmeshProvider->removeCrowdAgent(it->second);

            auto& registry = scene::EntityRegistry::getRegistry();
            auto enttEntity = internal::fromHandle(entity);
            if (registry.valid(enttEntity) && registry.all_of<components::NavmeshAgentComponent>(enttEntity))
            {
                auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
                agent.isActive = false;
                agent.crowdAgentIndex = -1;
            }

            entityToAgentIndex.erase(it);
            entityToTarget.erase(entity.id);
            entityStuckTimer.erase(entity.id);
            velocityTransitionFrames.erase(entity.id);
        }
    }

    void NavmeshAgentManager::setAgentDestination(EntityHandle entity, const glm::vec3& target)
    {
        // A scene bake is re-creating the crowd: issue this move when it is back (endCrowdRebuild).
        if (rebuildingCrowd)
        {
            deferredDestinations[entity.id] = target;
            return;
        }

        pendingStops.erase(entity.id);

        // Snap the requested destination onto the navmesh. A raw off-mesh point would
        // otherwise leave the crowd agent with no valid target (setCrowdAgentTarget's
        // findNearestPoly finds nothing) and trip false stuck-detection in updatePositions.
        // getClosestPoint returns the input unchanged when nothing is found, so each
        // candidate is validated with isPointOnNavmesh and the search widens on failure.
        glm::vec3 snapped;
        if (!resolveDestination(target, snapped))
        {
            // No navmesh poly within the widest search radius (or the navmesh isn't loaded
            // yet): clear any prior target so the agent idles cleanly instead of accumulating
            // a false "blocked" stuck timer. Logged so a dropped move order is diagnosable
            // rather than a silent freeze.
            vfLogWarning("NavmeshAgentManager: destination ({:.1f}, {:.1f}, {:.1f}) is more than "
                         "{:.0f} units off the navmesh (or navmesh not loaded) - move order dropped",
                         target.x, target.y, target.z, SNAP_SEARCH_RADII[std::size(SNAP_SEARCH_RADII) - 1]);
            stopAgent(entity);
            return;
        }

        // A direct per-agent destination supersedes any generic group steering.
        removeEntityFromGroup(entity.id);

        int agentIdx = ensureAgentRegistered(entity);
        if (agentIdx < 0)
            return;  // off-navmesh / crowd full: addCrowdAgent failed

        navmeshProvider->setCrowdAgentTarget(agentIdx, snapped);
        entityToTarget[entity.id] = snapped;
        entityStuckTimer.erase(entity.id);
    }

    void NavmeshAgentManager::removeEntityFromGroup(uint64_t entityId)
    {
        auto groupIt = entityToGroup.find(entityId);
        if (groupIt == entityToGroup.end())
            return;

        const uint64_t groupId = groupIt->second;
        entityToGroup.erase(groupIt);

        auto it = groups.find(groupId);
        if (it == groups.end())
            return;

        auto& members = it->second.members;
        members.erase(std::remove_if(members.begin(), members.end(),
            [entityId](const GroupMember& member)
            {
                return member.entityId == entityId;
            }), members.end());

        if (members.empty())
            groups.erase(it);
    }

    uint64_t NavmeshAgentManager::setGroupDestination(const std::vector<EntityHandle>& entities,
                                                      const glm::vec3& target,
                                                      const navigation::FormationParams& formation)
    {
        if (entities.empty())
            return 0;

        if (rebuildingCrowd)
        {
            vfLogWarning("NavmeshAgentManager: group move dropped - the navmesh is being rebaked");
            return 0;
        }

        navigation::FormationParams params = formation;
        params.spacing = std::max(0.1f, params.spacing);

        glm::vec3 snapped;
        if (!resolveDestination(target, snapped))
        {
            vfLogWarning("NavmeshAgentManager: group destination ({:.1f}, {:.1f}, {:.1f}) is more than "
                         "{:.0f} units off the navmesh (or navmesh not loaded) - group move dropped",
                         target.x, target.y, target.z, SNAP_SEARCH_RADII[std::size(SNAP_SEARCH_RADII) - 1]);
            for (const EntityHandle& entity : entities)
                stopAgent(entity);
            return 0;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<EntityHandle> validEntities;
        std::vector<glm::vec3> positions;
        validEntities.reserve(entities.size());
        positions.reserve(entities.size());

        glm::vec3 centroid{0.0f};
        for (const EntityHandle& entity : entities)
        {
            auto enttEntity = internal::fromHandle(entity);
            if (!registry.valid(enttEntity) ||
                !registry.all_of<components::TransformComponent, components::NavmeshAgentComponent>(enttEntity))
            {
                continue;
            }

            int agentIdx = ensureAgentRegistered(entity);
            if (agentIdx < 0)
                continue;

            // Navmesh-surface position: the pivot sits baseOffset above the surface the crowd walks.
            glm::vec3 position = registry.get<components::TransformComponent>(enttEntity).position;
            position.y -= registry.get<components::NavmeshAgentComponent>(enttEntity).baseOffset;
            validEntities.push_back(entity);
            positions.push_back(position);
            centroid += position;
        }

        if (validEntities.empty())
            return 0;

        centroid /= static_cast<float>(validEntities.size());

        glm::vec3 start = centroid;
        resolveDestination(centroid, start);

        glm::vec3 toDestination = snapped - centroid;
        if (toDestination.x * toDestination.x + toDestination.z * toDestination.z < 1e-6f)
            toDestination = glm::vec3(0.0f, 0.0f, 1.0f);
        const float facingYaw = glm::atan(toDestination.x, toDestination.z);

        std::vector<int> slotForUnit(validEntities.size(), 0);
        navigation::assignSlotsStable(positions, centroid, facingYaw, params, slotForUnit);

        GroupCorridor group;
        group.destination = snapped;
        group.formation = params;
        group.builtTileVersion = tileVersion ? tileVersion() : 0;
        group.corridor = navmeshProvider->findPath(start, snapped, 0.25f, 2.0f);
        if (!group.corridor.isValid || group.corridor.waypoints.empty())
        {
            group.corridor.isValid = true;
            group.corridor.waypoints = {start, snapped};
        }

        const uint64_t groupId = nextGroupId++;
        group.members.reserve(validEntities.size());

        for (size_t i = 0; i < validEntities.size(); ++i)
        {
            const EntityHandle entity = validEntities[i];
            removeEntityFromGroup(entity.id);

            const int slot = slotForUnit[i];
            const glm::vec3 slotLocal = navigation::formationSlotLocal(
                params.kind, slot, static_cast<int>(validEntities.size()), params.spacing);
            glm::vec3 slotWorld = navigation::toWorld(slotLocal, snapped, facingYaw);
            slotWorld.y = snapped.y;
            if (!navmeshProvider->isPointOnNavmesh(slotWorld, SNAP_ON_MESH_TOLERANCE))
            {
                glm::vec3 candidate = navmeshProvider->getClosestPoint(slotWorld, params.spacing * 2.0f + 1.0f);
                if (navmeshProvider->isPointOnNavmesh(candidate, SNAP_ON_MESH_TOLERANCE))
                    slotWorld = candidate;
            }

            entityToGroup[entity.id] = groupId;
            entityToTarget[entity.id] = slotWorld;
            entityStuckTimer.erase(entity.id);
            pendingStops.erase(entity.id);
            velocityTransitionFrames.erase(entity.id);

            GroupMember member;
            member.entityId = entity.id;
            member.slot = slot;
            member.lateralOffset = slotLocal.x;
            member.slotTarget = slotWorld;
            group.members.push_back(member);
        }

        groups[groupId] = std::move(group);
        return groupId;
    }

    void NavmeshAgentManager::stopAgent(EntityHandle entity)
    {
        removeEntityFromGroup(entity.id);
        deferredDestinations.erase(entity.id);
        pendingStops.erase(entity.id);

        auto it = entityToAgentIndex.find(entity.id);
        if (it != entityToAgentIndex.end())
        {
            navmeshProvider->stopCrowdAgent(it->second);
            entityToTarget.erase(entity.id);
            entityStuckTimer.erase(entity.id);
            velocityTransitionFrames.erase(entity.id);
        }
    }

    void NavmeshAgentManager::updateAgentConfig(EntityHandle entity, float maxSpeed, float maxAcceleration,
                                                int rootMotionDriven, float rootMotionSpeedScale, float turnSpeed)
    {
        // Persist onto the component first, so values set before the agent joins the
        // crowd (lazy registration on first setAgentDestination) survive and are read
        // by addAgent when it finally registers.
        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        bool disabledRootMotion = false;
        float configuredSpeed = maxSpeed;
        if (registry.valid(enttEntity) && registry.all_of<components::NavmeshAgentComponent>(enttEntity))
        {
            auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
            if (maxSpeed >= 0.0f) agent.maxSpeed = maxSpeed;
            if (maxAcceleration >= 0.0f) agent.maxAcceleration = maxAcceleration;
            if (rootMotionDriven >= 0)
            {
                const bool enable = (rootMotionDriven != 0);
                disabledRootMotion = agent.rootMotionDriven && !enable;
                agent.rootMotionDriven = enable;
            }
            if (rootMotionSpeedScale >= 0.0f) agent.rootMotionSpeedScale = rootMotionSpeedScale;
            if (turnSpeed >= 0.0f) agent.turnSpeed = turnSpeed;
            configuredSpeed = agent.maxSpeed;
        }

        auto it = entityToAgentIndex.find(entity.id);
        if (it == entityToAgentIndex.end()) return;

        navmeshProvider->updateCrowdAgentParams(it->second, maxSpeed, maxAcceleration);

        // When disabling root-motion pacing, restore the crowd to the configured maxSpeed.
        if (disabledRootMotion)
            navmeshProvider->updateCrowdAgentParams(it->second, configuredSpeed, -1.0f);
    }

    glm::vec3 NavmeshAgentManager::getAgentVelocity(EntityHandle entity) const
    {
        auto it = entityToAgentIndex.find(entity.id);
        if (it == entityToAgentIndex.end()) return glm::vec3(0.0f);
        return navmeshProvider->getCrowdAgentVelocity(it->second);
    }

    float NavmeshAgentManager::getAgentSpeed(EntityHandle entity) const
    {
        auto it = entityToAgentIndex.find(entity.id);
        if (it == entityToAgentIndex.end()) return 0.0f;
        return navmeshProvider->getCrowdAgentMaxSpeed(it->second);
    }

    std::optional<NavmeshAgentData> NavmeshAgentManager::getAgentData(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        if (!registry.valid(enttEntity) || !registry.all_of<components::NavmeshAgentComponent>(enttEntity))
            return std::nullopt;

        const auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
        NavmeshAgentData data;
        data.radius = agent.radius;
        data.height = agent.height;
        data.baseOffset = agent.baseOffset;
        data.maxSpeed = agent.maxSpeed;
        data.maxAcceleration = agent.maxAcceleration;
        data.turnSpeed = agent.turnSpeed;
        data.stoppingDistance = agent.stoppingDistance;
        data.avoidanceQuality = agent.avoidanceQuality;
        data.rootMotionDriven = agent.rootMotionDriven;
        data.rootMotionSpeedScale = agent.rootMotionSpeedScale;
        data.inCrowd = entityToAgentIndex.count(entity.id) > 0;
        return data;
    }

    bool NavmeshAgentManager::setAgentData(EntityHandle entity, const NavmeshAgentData& data)
    {
        if (!isUsableAgentData(data))
            return false;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        if (!registry.valid(enttEntity) || !registry.all_of<components::NavmeshAgentComponent>(enttEntity))
            return false;

        auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
        agent.radius = data.radius;
        agent.height = data.height;
        agent.baseOffset = data.baseOffset;
        agent.maxSpeed = data.maxSpeed;
        agent.maxAcceleration = data.maxAcceleration;
        agent.turnSpeed = data.turnSpeed;
        agent.stoppingDistance = data.stoppingDistance;
        agent.avoidanceQuality = static_cast<uint8_t>(data.avoidanceQuality);
        agent.rootMotionDriven = data.rootMotionDriven;
        agent.rootMotionSpeedScale = data.rootMotionSpeedScale;

        // turnSpeed, stoppingDistance, baseOffset and the root-motion fields are read every frame; the
        // crowd's own copy of the shape, speed and avoidance is pushed here (a root-motion-driven agent's
        // speed is re-derived from its clip on the next update).
        auto it = entityToAgentIndex.find(entity.id);
        if (it != entityToAgentIndex.end())
            navmeshProvider->updateCrowdAgentConfig(it->second, crowdConfigOf(agent));
        return true;
    }

    NavmeshAgentManager::GroupMoveStatus NavmeshAgentManager::getGroupStatus(uint64_t groupId) const
    {
        GroupMoveStatus status;
        auto it = groups.find(groupId);
        if (it == groups.end())
        {
            status.complete = groupId != 0;
            return status;
        }

        status.total = static_cast<int>(it->second.members.size());
        for (const GroupMember& member : it->second.members)
        {
            if (hasMemberArrived(member))
                ++status.arrived;
        }

        status.complete = status.total > 0 && status.arrived >= status.total;
        return status;
    }

    bool NavmeshAgentManager::hasMemberArrived(const GroupMember& member) const
    {
        if (member.arrived)
            return true;

        auto agentIt = entityToAgentIndex.find(member.entityId);
        if (agentIt == entityToAgentIndex.end())
            return false;

        const glm::vec3 pos = navmeshProvider->getCrowdAgentPosition(agentIt->second);
        return glm::distance(pos, member.slotTarget) <= ARRIVAL_DISTANCE;
    }

    std::vector<glm::vec3> NavmeshAgentManager::getGroupCorridor(uint64_t groupId) const
    {
        auto it = groups.find(groupId);
        if (it == groups.end())
            return {};
        return it->second.corridor.waypoints;
    }

    ::events::navmesh::NavigationDebugData NavmeshAgentManager::getDebugData() const
    {
        ::events::navmesh::NavigationDebugData data;
        data.suspendedAgents = static_cast<uint32_t>(suspendedAgents.size());
        data.waitingDestinations = static_cast<uint32_t>(deferredDestinations.size());
        data.rebuildingCrowd = rebuildingCrowd;

        data.agents.reserve(entityToAgentIndex.size());
        for (const auto& [entityId, agentIndex] : entityToAgentIndex)
        {
            ::events::navmesh::CrowdAgentRow row;
            row.entity = EntityHandle{entityId};
            row.position = navmeshProvider->getCrowdAgentPosition(agentIndex);
            row.velocity = navmeshProvider->getCrowdAgentVelocity(agentIndex);
            row.maxSpeed = navmeshProvider->getCrowdAgentMaxSpeed(agentIndex);
            if (auto it = entityToTarget.find(entityId); it != entityToTarget.end())
                row.target = it->second;
            if (auto it = entityStuckTimer.find(entityId); it != entityStuckTimer.end())
                row.stuckSeconds = it->second;
            if (auto it = entityToGroup.find(entityId); it != entityToGroup.end())
                row.groupId = it->second;
            data.agents.push_back(std::move(row));
        }

        data.groups.reserve(groups.size());
        for (const auto& [groupId, group] : groups)
        {
            ::events::navmesh::GroupMoveRow row;
            row.id = groupId;
            row.destination = group.destination;
            row.formation = group.formation.kind;
            row.corridor = group.corridor.waypoints;
            row.members.reserve(group.members.size());
            for (const GroupMember& member : group.members)
                row.members.push_back({EntityHandle{member.entityId}, hasMemberArrived(member)});
            data.groups.push_back(std::move(row));
        }
        return data;
    }

    bool NavmeshAgentManager::rebuildGroupCorridor(GroupCorridor& group, uint64_t currentVersion)
    {
        glm::vec3 centroid{0.0f};
        int count = 0;
        for (const GroupMember& member : group.members)
        {
            if (member.arrived)
                continue;

            auto agentIt = entityToAgentIndex.find(member.entityId);
            if (agentIt == entityToAgentIndex.end())
                continue;

            centroid += navmeshProvider->getCrowdAgentPosition(agentIt->second);
            ++count;
        }

        if (count <= 0)
        {
            group.builtTileVersion = currentVersion;
            return false;
        }

        centroid /= static_cast<float>(count);
        glm::vec3 start = centroid;
        resolveDestination(centroid, start);

        navigation::NavPath path = navmeshProvider->findPath(start, group.destination, 0.25f, 2.0f);
        if (!path.isValid || path.waypoints.empty())
        {
            path.isValid = true;
            path.waypoints = {start, group.destination};
        }

        group.corridor = std::move(path);
        group.builtTileVersion = currentVersion;
        return true;
    }

    void NavmeshAgentManager::updateGroupSteering(float)
    {
        if (groups.empty())
            return;

        const uint64_t currentVersion = tileVersion ? tileVersion() : 0;
        int repaths = 0;

        for (auto& groupEntry : groups)
        {
            GroupCorridor& group = groupEntry.second;
            if (navigation::corridorStale(group.builtTileVersion, currentVersion) &&
                repaths < MAX_GROUP_REPATHS_PER_FRAME)
            {
                rebuildGroupCorridor(group, currentVersion);
                ++repaths;
            }

            const float totalLength = navigation::corridorTotalLength(group.corridor);
            const float finalApproachRadius = std::max(group.formation.spacing * 2.0f, 4.0f);
            for (GroupMember& member : group.members)
            {
                if (member.arrived)
                {
                    holdGroupMemberAtStop(member.entityId);
                    continue;
                }

                auto agentIt = entityToAgentIndex.find(member.entityId);
                if (agentIt == entityToAgentIndex.end())
                    continue;

                const int agentIdx = agentIt->second;
                const glm::vec3 pos = navmeshProvider->getCrowdAgentPosition(agentIdx);
                const float maxSpeed = navmeshProvider->getCrowdAgentMaxSpeed(agentIdx);
                glm::vec3 velocity{0.0f};

                const auto projection = navigation::projectOntoCorridor(group.corridor, pos);
                const float remaining = std::max(0.0f, totalLength - projection.arcLength);
                const glm::vec3 toSlot = member.slotTarget - pos;
                const glm::vec3 planarToSlot{toSlot.x, 0.0f, toSlot.z};
                const float slotDist = glm::length(planarToSlot);

                if (slotDist <= ARRIVAL_DISTANCE)
                {
                    member.arrived = true;
                    velocity = glm::vec3(0.0f);
                }
                else if (remaining <= finalApproachRadius)
                {
                    const float slowRadius = std::max(ARRIVAL_DISTANCE * 3.0f, 1.0f);
                    const float scale = std::clamp(slotDist / slowRadius, 0.2f, 1.0f);
                    velocity = planarToSlot / slotDist * maxSpeed * scale;
                }
                else
                {
                    navigation::CorridorFollowParams params;
                    params.lookAhead = std::max(group.formation.spacing, 2.0f);
                    params.arriveRadius = std::max(ARRIVAL_DISTANCE, group.formation.spacing * 0.5f);
                    params.lateralOffset = member.lateralOffset;
                    params.corridorHalfWidth = std::max(group.formation.spacing * 2.0f, 0.25f);
                    velocity = navigation::corridorFollowVelocity(group.corridor, pos, maxSpeed, params);
                }

                navmeshProvider->overrideCrowdAgentVelocity(agentIdx, velocity);
            }
        }
    }

    void NavmeshAgentManager::holdGroupMemberAtStop(uint64_t entityId)
    {
        auto agentIt = entityToAgentIndex.find(entityId);
        if (agentIt == entityToAgentIndex.end())
            return;

        // Group steering drives Detour with requestMoveVelocity(). Once a member
        // reaches its slot, keep submitting a zero velocity target until the group
        // completes or a new order replaces it; otherwise the agent may keep the
        // previous velocity request and drift through the destination.
        navmeshProvider->overrideCrowdAgentVelocity(agentIt->second, glm::vec3(0.0f));
    }

    void NavmeshAgentManager::markGroupMemberArrived(uint64_t entityId)
    {
        auto groupIt = entityToGroup.find(entityId);
        if (groupIt == entityToGroup.end())
            return;

        auto it = groups.find(groupIt->second);
        if (it == groups.end())
            return;

        for (GroupMember& member : it->second.members)
        {
            if (member.entityId == entityId)
            {
                member.arrived = true;
                holdGroupMemberAtStop(entityId);
                break;
            }
        }
    }

    void NavmeshAgentManager::markGroupNeedsRepath(uint64_t entityId)
    {
        auto groupIt = entityToGroup.find(entityId);
        if (groupIt == entityToGroup.end())
            return;

        auto it = groups.find(groupIt->second);
        if (it != groups.end())
            it->second.builtTileVersion = UINT64_MAX;
    }

    void NavmeshAgentManager::finishCompletedGroups()
    {
        if (groups.empty())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<events::navmesh::GroupReachedDestinationNotification> completed;

        for (auto& [groupId, group] : groups)
        {
            bool allArrived = !group.members.empty();
            for (GroupMember& member : group.members)
            {
                if (!member.arrived)
                {
                    auto agentIt = entityToAgentIndex.find(member.entityId);
                    if (agentIt != entityToAgentIndex.end())
                    {
                        const glm::vec3 pos = navmeshProvider->getCrowdAgentPosition(agentIt->second);
                        if (glm::distance(pos, member.slotTarget) <= ARRIVAL_DISTANCE)
                        {
                            member.arrived = true;
                            holdGroupMemberAtStop(member.entityId);
                        }
                    }
                }

                allArrived = allArrived && member.arrived;
            }

            if (allArrived)
            {
                events::navmesh::GroupReachedDestinationNotification notif;
                notif.groupId = groupId;
                for (const GroupMember& member : group.members)
                    notif.entities.push_back(EntityHandle{member.entityId});
                completed.push_back(std::move(notif));
            }
        }

        for (const auto& group : completed)
        {
            for (const EntityHandle unit : group.entities)
            {
                entityToGroup.erase(unit.id);
                entityToTarget.erase(unit.id);
                entityStuckTimer.erase(unit.id);
            }
            groups.erase(group.groupId);
        }

        // As in updatePositions: after the walk, and without the units that a callback destroyed or sent on.
        for (auto& group : completed)
        {
            std::erase_if(group.entities, [this, &registry](EntityHandle unit)
                { return !registry.valid(internal::fromHandle(unit)) || entityToTarget.contains(unit.id); });
            if (!group.entities.empty())
                ::events::EventDispatcher::instance().publish(group);
        }
    }

    void NavmeshAgentManager::updatePositions(float deltaTime)
    {
        if (entityToAgentIndex.empty())
        {
            return;
        }

        // VK-1408: for root-motion-driven agents, set the crowd maxSpeed from the
        // animation's per-frame ground speed BEFORE updateCrowd, so the clip paces the
        // unit (no double-move, no foot slide). An animator samples every frame it plays,
        // on or off screen (VK-1850); without a fresh sample (paused, or no animator) fall
        // back to the configured maxSpeed.
        {
            auto& rmRegistry = scene::EntityRegistry::getRegistry();
            for (const auto& [entityId, agentIdx] : entityToAgentIndex)
            {
                auto enttEntity = internal::fromHandle(EntityHandle{entityId});
                if (!rmRegistry.valid(enttEntity) ||
                    !rmRegistry.all_of<components::NavmeshAgentComponent>(enttEntity))
                    continue;
                auto& agent = rmRegistry.get<components::NavmeshAgentComponent>(enttEntity);
                if (!agent.rootMotionDriven)
                    continue;

                float spd;
                if (agent.rootMotionFresh)
                {
                    spd = navigation::computeRootMotionCrowdSpeed(
                        agent.rootMotionPlanarDistance, deltaTime,
                        agent.rootMotionSpeedSmoothed, agent.maxSpeed);
                    agent.rootMotionFresh = false;
                }
                else
                {
                    spd = agent.maxSpeed;
                    agent.rootMotionSpeedSmoothed = agent.maxSpeed;
                }
                navmeshProvider->updateCrowdAgentParams(agentIdx, spd, -1.0f);
            }
        }

        updateGroupSteering(deltaTime);

        navmeshProvider->updateCrowd(deltaTime);

        // Process velocity transitions for recently-resumed agents
        if (!velocityTransitionFrames.empty())
        {
            auto transIt = velocityTransitionFrames.begin();
            while (transIt != velocityTransitionFrames.end())
            {
                transIt->second--;
                if (transIt->second <= 0)
                {
                    auto agentIt = entityToAgentIndex.find(transIt->first);
                    auto targetIt = entityToTarget.find(transIt->first);
                    if (agentIt != entityToAgentIndex.end() && targetIt != entityToTarget.end() &&
                        entityToGroup.find(transIt->first) == entityToGroup.end())
                    {
                        navmeshProvider->setCrowdAgentTarget(agentIt->second, targetIt->second);
                    }
                    transIt = velocityTransitionFrames.erase(transIt);
                }
                else
                {
                    ++transIt;
                }
            }
        }

        auto& registry = scene::EntityRegistry::getRegistry();

        const auto targetOf = [this](uint64_t entityId) -> std::optional<glm::vec3>
        {
            const auto it = entityToTarget.find(entityId);
            return it == entityToTarget.end() ? std::nullopt : std::optional(it->second);
        };
        struct AgentEvent
        {
            EntityHandle entity;
            bool reached; // else blocked
            std::optional<glm::vec3> target;
        };
        std::vector<AgentEvent> agentEvents;

        for (const auto& [entityId, agentIdx] : entityToAgentIndex)
        {
            EntityHandle handle{entityId};
            auto enttEntity = internal::fromHandle(handle);
            if (!registry.valid(enttEntity) || !registry.all_of<components::TransformComponent>(enttEntity))
            {
                continue;
            }

            // The agent's tuning
            float baseOffset = 0.0f;
            float turnSpeed = 0.0f;
            float arrivalDist = ARRIVAL_DISTANCE;
            float stoppingDist = 0.0f;
            float stuckVelThresh = STUCK_VELOCITY_THRESHOLD;
            float stuckTimeThresh = STUCK_TIME_THRESHOLD;
            if (const auto* agentComp = registry.try_get<components::NavmeshAgentComponent>(enttEntity))
            {
                baseOffset = agentComp->baseOffset;
                turnSpeed = agentComp->turnSpeed;
                arrivalDist = agentComp->arrivalDistance;
                stoppingDist = agentComp->stoppingDistance;
                stuckVelThresh = agentComp->stuckVelocityThreshold;
                stuckTimeThresh = agentComp->stuckTimeThreshold;
            }

            glm::vec3 agentPos = navmeshProvider->getCrowdAgentPosition(agentIdx);
            auto& transform = registry.get<components::TransformComponent>(enttEntity);
            // The crowd moves a navmesh surface point; the entity's pivot sits baseOffset above it.
            transform.position = agentPos + glm::vec3(0.0f, baseOffset, 0.0f);

            // Face the travel direction (yaw about Y) when actually moving, so the
            // mesh turns toward its path instead of sliding sideways. rotation is
            // euler degrees; forward is +Z (flip +180 in content if a mesh faces -Z).
            glm::vec3 agentVel = navmeshProvider->getCrowdAgentVelocity(agentIdx);
            if (agentVel.x * agentVel.x + agentVel.z * agentVel.z > 1e-4f)
            {
                const float targetYaw = glm::degrees(glm::atan(agentVel.x, agentVel.z));

                if (turnSpeed <= 0.0f)
                {
                    transform.rotation.y = targetYaw;  // instant snap (default / back-compat)
                }
                else
                {
                    // Rotate toward the heading by at most turnSpeed*dt, the shortest way
                    // around +-180 deg, so a fast unit eases into the turn instead of
                    // snapping (which reads as a forward "jump").
                    float diff = targetYaw - transform.rotation.y;
                    while (diff > 180.0f) diff -= 360.0f;
                    while (diff < -180.0f) diff += 360.0f;
                    const float maxStep = turnSpeed * deltaTime;
                    transform.rotation.y += glm::clamp(diff, -maxStep, maxStep);
                }
            }

            transform.isDirty = true;

            // Check arrival, stopping distance and blocked state
            auto targetIt = entityToTarget.find(entityId);
            if (targetIt != entityToTarget.end())
            {
                // Group members arrive at their formation slot; only a lone agent stops short (VK-1660).
                const bool inGroup = entityToGroup.find(entityId) != entityToGroup.end();
                const float stopDist = inGroup ? 0.0f : stoppingDist;

                float distToTarget = glm::distance(agentPos, targetIt->second);

                if (distToTarget <= std::max(arrivalDist, stopDist))
                {
                    if (stopDist > 0.0f)
                    {
                        if (distToTarget <= stopDist)
                            navmeshProvider->stopCrowdAgent(agentIdx);
                        else
                            pendingStops[entityId] = targetIt->second; // stop once within stopDist
                    }

                    markGroupMemberArrived(entityId);
                    entityToTarget.erase(targetIt);
                    entityStuckTimer.erase(entityId);

                    agentEvents.push_back({handle, true, targetOf(entityId)});
                }
                else
                {
                    glm::vec3 velocity = navmeshProvider->getCrowdAgentVelocity(agentIdx);
                    float speed = glm::length(velocity);

                    if (speed < stuckVelThresh)
                    {
                        entityStuckTimer[entityId] += deltaTime;
                        if (entityStuckTimer[entityId] >= stuckTimeThresh)
                        {
                            if (inGroup)
                                markGroupNeedsRepath(entityId);
                            else
                                entityToTarget.erase(targetIt);
                            entityStuckTimer.erase(entityId);

                            agentEvents.push_back({handle, false, targetOf(entityId)});
                        }
                    }
                    else
                    {
                        entityStuckTimer.erase(entityId);
                    }
                }
            }
            else
            {
                // Already arrived (arrivalDistance) and still closing in: stop at stoppingDistance.
                auto stopIt = pendingStops.find(entityId);
                if (stopIt != pendingStops.end() && glm::distance(agentPos, stopIt->second) <= stoppingDist)
                {
                    navmeshProvider->stopCrowdAgent(agentIdx);
                    pendingStops.erase(stopIt);
                }
            }
        }

        // After the walk, and each only if it is still true: a callback may destroy agents or send them elsewhere.
        for (const AgentEvent& event : agentEvents)
        {
            if (!registry.valid(internal::fromHandle(event.entity)) || targetOf(event.entity.id) != event.target)
                continue;

            if (event.reached)
            {
                events::navmesh::AgentReachedDestinationNotification notif;
                notif.entity = event.entity;
                ::events::EventDispatcher::instance().publish(notif);
            }
            else
            {
                events::navmesh::AgentPathBlockedNotification notif;
                notif.entity = event.entity;
                ::events::EventDispatcher::instance().publish(notif);
            }
        }
        finishCompletedGroups();
    }

    void NavmeshAgentManager::suspendAgentsOnUnloadedTiles(
        const std::vector<navigation::NavmeshTileCoord>& unloadedTiles)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> unloadedSet(
            unloadedTiles.begin(), unloadedTiles.end());

        auto toRemove = std::vector<uint64_t>();

        for (const auto& [entityId, agentIdx] : entityToAgentIndex)
        {
            glm::vec3 agentPos = navmeshProvider->getCrowdAgentPosition(agentIdx);
            auto tileCoord = worldToTileCoord(agentPos);

            if (unloadedSet.count(tileCoord))
            {
                SuspendedAgent suspended;
                suspended.entityId = entityId;
                suspended.position = agentPos;
                suspended.velocity = navmeshProvider->getCrowdAgentVelocity(agentIdx);

                auto targetIt = entityToTarget.find(entityId);
                if (targetIt != entityToTarget.end())
                {
                    suspended.target = targetIt->second;
                    suspended.hasTarget = true;
                }
                else
                {
                    suspended.target = glm::vec3(0.0f);
                    suspended.hasTarget = false;
                }

                auto enttEntity = internal::fromHandle(EntityHandle{entityId});
                if (registry.valid(enttEntity) && registry.all_of<components::NavmeshAgentComponent>(enttEntity))
                {
                    auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);
                    agent.isSuspended = true;
                    agent.suspendedPosition = agentPos;
                    agent.suspendedTarget = suspended.target;
                    agent.hasSuspendedTarget = suspended.hasTarget;
                }

                navmeshProvider->removeCrowdAgent(agentIdx);
                suspendedAgents.push_back(suspended);
                toRemove.push_back(entityId);
            }
        }

        for (uint64_t id : toRemove)
        {
            entityToAgentIndex.erase(id);
            entityToTarget.erase(id);
            entityStuckTimer.erase(id);
            pendingStops.erase(id);
            velocityTransitionFrames.erase(id);
        }

        // Agents standing on still-loaded tiles whose TARGET tile just unloaded
        // would chase an unreachable goal — re-issue the target so Detour
        // re-plans to the nearest reachable point
        for (const auto& [entityId, agentIdx] : entityToAgentIndex)
        {
            auto targetIt = entityToTarget.find(entityId);
            if (targetIt == entityToTarget.end())
                continue;

            if (unloadedSet.count(worldToTileCoord(targetIt->second)) &&
                entityToGroup.find(entityId) == entityToGroup.end())
                navmeshProvider->setCrowdAgentTarget(agentIdx, targetIt->second);
        }
    }

    void NavmeshAgentManager::resumeAgentsOnLoadedTiles(
        const std::vector<navigation::NavmeshTileCoord>& loadedTiles)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        std::unordered_set<navigation::NavmeshTileCoord, navigation::NavmeshTileCoordHash> loadedSet(
            loadedTiles.begin(), loadedTiles.end());

        auto it = suspendedAgents.begin();
        while (it != suspendedAgents.end())
        {
            auto tileCoord = worldToTileCoord(it->position);
            if (loadedSet.count(tileCoord))
            {
                auto enttEntity = internal::fromHandle(EntityHandle{it->entityId});
                if (registry.valid(enttEntity) && registry.all_of<components::NavmeshAgentComponent>(enttEntity))
                {
                    auto& agent = registry.get<components::NavmeshAgentComponent>(enttEntity);

                    // it->position is the crowd's own surface point (no baseOffset to remove)
                    int agentIdx = addCrowdAgentFor(it->position, agent);

                    if (agentIdx >= 0)
                    {
                        entityToAgentIndex[it->entityId] = agentIdx;
                        agent.isActive = true;
                        agent.isSuspended = false;
                        agent.crowdAgentIndex = agentIdx;

                        if (it->hasTarget)
                        {
                            if (entityToGroup.find(it->entityId) == entityToGroup.end())
                                navmeshProvider->setCrowdAgentTarget(agentIdx, it->target);
                            entityToTarget[it->entityId] = it->target;
                        }

                        // If agent had meaningful velocity, use velocity override for smooth transition
                        float speed = glm::length(it->velocity);
                        if (speed > 0.01f)
                        {
                            navmeshProvider->overrideCrowdAgentVelocity(agentIdx, it->velocity);
                            velocityTransitionFrames[it->entityId] = VELOCITY_TRANSITION_FRAMES;
                        }
                    }
                }

                it = suspendedAgents.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void NavmeshAgentManager::beginCrowdRebuild()
    {
        // Moves in progress (entityToTarget: arrival, stop and stuck detection erase them) resume on the
        // new crowd - endCrowdRebuild issues them again with the destinations set meanwhile.
        std::unordered_map<uint64_t, glm::vec3> moving = std::move(entityToTarget);
        releaseAllAgents();
        rebuildingCrowd = true;
        deferredDestinations = std::move(moving);
    }

    void NavmeshAgentManager::endCrowdRebuild()
    {
        if (!rebuildingCrowd)
            return;

        rebuildingCrowd = false;
        auto deferred = std::move(deferredDestinations);
        deferredDestinations.clear();
        for (const auto& [entityId, target] : deferred)
            setAgentDestination(EntityHandle{entityId}, target);
    }

    void NavmeshAgentManager::releaseAllAgents()
    {
        for (const auto& [entityId, agentIdx] : entityToAgentIndex)
            navmeshProvider->removeCrowdAgent(agentIdx);

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshAgentComponent>();
        for (auto entity : view)
        {
            auto& agent = view.get<components::NavmeshAgentComponent>(entity);
            agent.isActive = false;
            agent.isSuspended = false;
            agent.crowdAgentIndex = -1;
            agent.hasSuspendedTarget = false;
        }

        entityToAgentIndex.clear();
        entityToTarget.clear();
        entityStuckTimer.clear();
        pendingStops.clear();
        rebuildingCrowd = false;
        deferredDestinations.clear();
        suspendedAgents.clear();
        velocityTransitionFrames.clear();
        groups.clear();
        entityToGroup.clear();
    }
}
