#include "DamagePropagationManager.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/destruction/DestructionEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include <scene/EditorSandbox.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/Entity.hpp>
#include <scene/HierarchyMatrix.hpp>
#include <components/Components.hpp>
#include "DestructionHelpers.hpp"
#include <print/Log.hpp>
#include <algorithm>
#include <vector>

namespace services
{
    using namespace services::destruction_internal;

    namespace
    {
        // Closer than this to the centre there is no direction to read.
        constexpr float centreDistance = 0.001f;

        // VK-1844: an entity exactly at the centre (an agent passes the position it read) gets the full effect,
        // upwards. It was skipped, so the most direct hit did nothing.
        float falloffAt(float distance, float radius)
        {
            return distance < centreDistance ? 1.0f : 1.0f - (distance / radius);
        }

        glm::vec3 directionFrom(const glm::vec3& centre, const glm::vec3& position, float distance)
        {
            return distance < centreDistance ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::normalize(position - centre);
        }
    }

    DamagePropagationManager::DamagePropagationManager(PropagationConfig config)
        : config(config)
    {
    }

    void DamagePropagationManager::queuePropagation(const PropagationRequest& request)
    {
        if (request.depth >= config.maxPropagationDepth)
        {
            return;
        }

        if (propagationQueue.size() < config.maxQueueSize)
        {
            propagationQueue.push_back(request);
        }
    }

    void DamagePropagationManager::queueExplosion(const ExplosionRequest& request)
    {
        if (explosionQueue.size() < config.maxQueueSize)
        {
            explosionQueue.push_back(request);
        }
    }

    void DamagePropagationManager::update()
    {
        uint32_t processed = 0;

        while (!propagationQueue.empty() && processed < config.maxDamagesPerFrame)
        {
            auto req = std::move(propagationQueue.front());
            propagationQueue.pop_front();

            applyRadialDamage(req);
            ++processed;
        }

        while (!explosionQueue.empty() && processed < config.maxDamagesPerFrame)
        {
            auto req = std::move(explosionQueue.front());
            explosionQueue.pop_front();

            PropagationRequest propReq;
            propReq.epicenter = req.center;
            propReq.radius = req.radius;
            propReq.baseDamage = req.damage;
            propReq.damageType = req.damageType;
            propReq.impactDirection = glm::vec3(0.0f, 1.0f, 0.0f);
            propReq.depth = req.depth;
            applyRadialDamage(propReq);
            applyExplosionForces(req.center, req.radius, req.force, req.upwardBias);

            // Publish explosion notification
            ::events::destruction::ExplosionOccurredNotification notification;
            notification.center = req.center;
            notification.radius = req.radius;
            notification.damage = req.damage;
            notification.force = req.force;
            ::events::EventDispatcher::instance().publish(notification);

            ++processed;
        }
    }

    void DamagePropagationManager::reset()
    {
        propagationQueue.clear();
        explosionQueue.clear();
    }

    void DamagePropagationManager::applyRadialDamage(const PropagationRequest& request)
    {
        if (request.depth + 1 > config.maxPropagationDepth)
        {
            return;
        }

        if (!(request.radius > 0.0f))
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        // VK-1844: damage deletes an entity that breaks, and its children, so the view must not be walked meanwhile:
        // it could skip an entity or read a deleted one. Collected first, each is checked again at its turn.
        auto view = registry.view<components::DestructibleComponent, components::TransformComponent>();
        const std::vector<entt::entity> targets(view.begin(), view.end());
        for (const entt::entity entity : targets)
        {
            if (!registry.valid(entity) ||
                !registry.all_of<components::DestructibleComponent, components::TransformComponent>(entity) ||
                registry.get<components::DestructibleComponent>(entity).isDestroyed ||
                !scene::isActiveInScene(registry, entity))
            {
                continue;
            }

            const glm::vec3 position = scene::composeWorldPosition(registry, entity); // VK-1874
            float dist = glm::distance(position, request.epicenter);

            if (dist > request.radius)
            {
                continue;
            }

            float actualDamage = request.baseDamage * falloffAt(dist, request.radius);
            if (actualDamage < 0.1f)
            {
                continue;
            }

            glm::vec3 direction = directionFrom(request.epicenter, position, dist);

            EntityHandle handle;
            handle.id = static_cast<uint64_t>(static_cast<uint32_t>(entity));

            ::events::destruction::ApplyDamageCommand cmd;
            cmd.entity = handle;
            cmd.amount = actualDamage;
            cmd.damageType = request.damageType;
            cmd.impactPoint = position;
            cmd.impactDirection = direction;
            cmd.propagationDepth = request.depth + 1;
            dispatcher.execute(cmd);
        }

        vfLogDebug("Propagation: radial damage at ({:.1f},{:.1f},{:.1f}) radius={:.1f} depth={}",
                     request.epicenter.x, request.epicenter.y, request.epicenter.z,
                     request.radius, request.depth);
    }

    void DamagePropagationManager::applyExplosionForces(const glm::vec3& center, float radius,
                                                         float force, float upwardBias)
    {
        if (!(radius > 0.0f))
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        auto view = registry.view<components::TransformComponent, components::RigidBodyComponent>();
        for (auto entity : view)
        {
            const glm::vec3 position = scene::composeWorldPosition(registry, entity); // VK-1874
            float dist = glm::distance(position, center);

            if (dist > radius)
            {
                continue;
            }

            float falloff = falloffAt(dist, radius);
            glm::vec3 direction = directionFrom(center, position, dist);

            glm::vec3 impulse = direction * force * falloff;
            impulse.y += force * upwardBias * falloff;

            EntityHandle handle;
            handle.id = static_cast<uint64_t>(static_cast<uint32_t>(entity));

            ::events::physics::ApplyImpulseCommand impulseCmd;
            impulseCmd.entity = handle;
            impulseCmd.impulse = impulse;
            dispatcher.execute(impulseCmd);
        }
    }
}
