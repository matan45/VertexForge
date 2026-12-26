#pragma once

#include "../../interfaces/destruction/IDestructionService.hpp"
#include "../../events/EventTypes.hpp"
#include "DebrisManager.hpp"
#include "FractureCentres.hpp"
#include <components/CoreComponents.hpp>
#include <memory>
#include <optional>
#include <vector>
#include <unordered_map>

namespace services
{
    class DebrisManager;
    class DestructionEffectsManager;
    class DamagePropagationManager;

    class DestructionServiceImpl : public IDestructionService
    {
    public:
        DestructionServiceImpl();
        ~DestructionServiceImpl() override;

        void registerEventHandlers() override;
        void update(float deltaTime) override;

        void applyDamage(EntityHandle entity, float amount, components::DamageType type,
                         const glm::vec3& impactPoint, const glm::vec3& impactDir,
                         uint32_t propagationDepth = 0) override;
        void triggerDestruction(EntityHandle entity,
                                const glm::vec3& impactPoint, const glm::vec3& impactDir, float force,
                                uint32_t propagationDepth = 0) override;
        float getHealth(EntityHandle entity) const override;
        bool isDestroyed(EntityHandle entity) const override;

    private:
        ::events::SubscriptionToken collisionToken{};
        ::events::SubscriptionToken modeChangedToken{};
        ::events::SubscriptionToken sceneClearedToken{};
        ::events::SubscriptionToken cameraPositionToken{};
        // VK-1828: only the instance that registered the command/query handlers removes them again.
        bool handlersRegistered = false;
        std::unique_ptr<DebrisManager> debrisManager;
        std::unique_ptr<DestructionEffectsManager> effectsManager;
        std::unique_ptr<DamagePropagationManager> propagationManager;
        uint32_t frameNumber = 0;
        // VK-1849: where the last frame was rendered from (Play: the game camera). Written on the main thread by the
        // hosts' publish, in a task that runs after the Destruction task which reads it, so it needs no lock. Kept
        // through a scene clear: the next frame replaces it.
        std::optional<glm::vec3> cameraPosition;

        void registerCollisionHandler();
        // VK-1828: on SceneClearedNotification. The clear destroyed every fragment, pooled fragment and decal, so
        // this forgets their ids and the queued work and deletes nothing.
        void forgetScene();

        void spawnFragments(EntityHandle entity,
                           const glm::vec3& impactPoint, const glm::vec3& impactDir, float force,
                           uint32_t propagationDepth = 0);
        std::vector<FragmentSpawnRequest> buildSpawnRequests(
            const components::DestructibleComponent& destructible,
            const components::TransformComponent& transform,
            const glm::mat4& sourceWorld,
            const MaterialData& sourceMaterial,
            EntityHandle entity,
            const glm::vec3& fragmentDir, float force);
        static glm::vec3 computeFragmentImpulse(const glm::vec3& impactDir,
                                                  uint32_t fragmentIndex, uint32_t fragmentCount,
                                                  float force);

        // VK-1842: per fracture mesh path ("guid:<asset>" when the reference resolves to no path), its fragment centres
        // and whether they were read (logged once per entry).
        std::unordered_map<std::string, destruction_internal::FractureCentres> fragmentOffsetCache;
    };
}
