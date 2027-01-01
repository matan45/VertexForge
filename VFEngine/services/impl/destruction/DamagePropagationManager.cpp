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

        propagationQueue.push_back(request); // No limit: each broken object queues one.
    }

    bool DamagePropagationManager::queueExplosion(const ExplosionRequest& request)
    {
        if (explosionQueue.size() < config.maxQueuedExplosions)
        {
            explosionQueue.push_back(request);
            return true;
        }
        if (!fullReported)
        {
            fullReported = true;
            vfLogWarning("Destruction: {} explosions are waiting already; further ones are dropped until they are done",
                         config.maxQueuedExplosions);
        }
        return false;
    }

    void DamagePropagationManager::update()
    {
        for (uint32_t processed = 0; processed < config.maxDamagesPerFrame; ++processed)
        {
            // In turns: a chain of breaks can be long, and a script's explosion must not wait for the end of it.
            const bool explosionsTurn = propagationQueue.empty() || processed % 2 == 1;
            if (explosionsTurn && !explosionQueue.empty())
                processExplosion();
            else if (!propagationQueue.empty())
                processPropagation();
            else
                break;
        }
        if (explosionQueue.empty())
            fullReported = false; // the next time it fills up is news again
    }

    // Both take the request out of its queue first: a subscriber may clear the scene, and the queues with it.
    void DamagePropagationManager::processPropagation()
    {
        const PropagationRequest request = std::move(propagationQueue.front());
        propagationQueue.pop_front();
        applyRadialDamage(request);
    }

    void DamagePropagationManager::processExplosion()
    {
        const ExplosionRequest request = std::move(explosionQueue.front());
        explosionQueue.pop_front();

        PropagationRequest damage;
        damage.epicenter = request.center;
        damage.radius = request.radius;
        damage.baseDamage = request.damage;
        damage.damageType = request.damageType;
        damage.impactDirection = glm::vec3(0.0f, 1.0f, 0.0f);
        damage.depth = request.depth;
        applyRadialDamage(damage);
        applyExplosionForces(request.center, request.radius, request.force, request.upwardBias);

        ::events::destruction::ExplosionOccurredNotification notification;
        notification.center = request.center;
        notification.radius = request.radius;
        notification.damage = request.damage;
        notification.force = request.force;
        ::events::EventDispatcher::instance().publish(notification);
    }

    void DamagePropagationManager::reset()
    {
        propagationQueue.clear();
        explosionQueue.clear();
        fullReported = false;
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
