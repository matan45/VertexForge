#pragma once

#include "../../data/EntityHandle.hpp"
#include <components/DestructionComponents.hpp>
#include <glm/glm.hpp>
#include <deque>
#include <cstdint>

namespace services
{
    struct PropagationConfig
    {
        uint32_t maxPropagationDepth = 3;
        uint32_t maxDamagesPerFrame = 4;
        uint32_t maxQueuedExplosions = 64;
    };

    struct PropagationRequest
    {
        glm::vec3 epicenter{0.0f};
        float radius = 5.0f;
        float baseDamage = 50.0f;
        components::DamageType damageType = components::DamageType::Explosive;
        glm::vec3 impactDirection{0.0f};
        uint32_t depth = 0;
    };

    struct ExplosionRequest
    {
        glm::vec3 center{0.0f};
        float radius = 5.0f;
        float damage = 100.0f;
        float force = 20.0f;
        components::DamageType damageType = components::DamageType::Explosive;
        float upwardBias = 0.3f;
        uint32_t depth = 0;
    };

    class DamagePropagationManager
    {
    public:
        explicit DamagePropagationManager(PropagationConfig config = {});

        void queuePropagation(const PropagationRequest& request);
        // VK-1954: false when maxQueuedExplosions wait already; the explosion is lost then.
        bool queueExplosion(const ExplosionRequest& request);
        void update();
        void reset();

        const PropagationConfig& getConfig() const { return config; }
        uint32_t queuedExplosions() const { return static_cast<uint32_t>(explosionQueue.size()); }
        uint32_t queuedPropagations() const { return static_cast<uint32_t>(propagationQueue.size()); }

    private:
        PropagationConfig config;
        std::deque<PropagationRequest> propagationQueue;
        std::deque<ExplosionRequest> explosionQueue;
        bool fullReported = false; // the full explosion queue was logged; false again once it is empty

        void processPropagation();
        void processExplosion();
        void applyRadialDamage(const PropagationRequest& request);
        void applyExplosionForces(const glm::vec3& center, float radius, float force,
                                  float upwardBias);
    };
}
