#pragma once

#include "../../data/DestructionStateData.hpp"
#include "../../interfaces/destruction/IDestructionService.hpp"
#include "../../events/EventTypes.hpp"
#include "DebrisManager.hpp"
#include "FractureCentres.hpp"
#include <components/CoreComponents.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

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

        size_t getSourceNameCount() const { return sourceNames.size(); }

    private:
        static constexpr uint32_t maxFragmentsPerEntity = 100;
        static constexpr size_t maxSourceNames = 256;

        ::events::SubscriptionToken collisionToken{};
        ::events::SubscriptionToken modeChangedToken{};
        ::events::SubscriptionToken sceneClearedToken{};
        ::events::SubscriptionToken cameraPositionToken{};
        ::events::SubscriptionToken assetReloadedToken{};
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
        // VK-1844: the name of each broken entity by its id. The entity is deleted when it breaks, and its pieces keep
        // only the id. At maxSourceNames, the names no piece refers to any more are dropped.
        std::unordered_map<uint64_t, std::string> sourceNames;
        // The entities whose break is running, scripts' onDestroyed included. Each breaks once.
        std::unordered_set<uint64_t> breakingEntities;

        void registerCollisionHandler();
        // VK-1828: on SceneClearedNotification. The clear destroyed every fragment, pooled fragment and decal, so
        // this forgets their ids and the queued work and deletes nothing.
        void forgetScene();

        void rememberSourceName(EntityHandle entity);
        // DestructionStateCapture.cpp
        DestructionStateData captureState(bool includeDestructibles, bool includeFragments) const;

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
