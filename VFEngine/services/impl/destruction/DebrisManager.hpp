#pragma once

#include "../../data/EntityHandle.hpp"
#include "../../data/DTOs.hpp"
#include <destruction/FragmentPool.hpp>
#include <asset/AssetRef.hpp>
#include <components/DestructionComponents.hpp>
#include <glm/glm.hpp>
#include <entt/entt.hpp>
#include <vector>
#include <deque>
#include <cstdint>
#include <optional>

namespace services
{
    struct DebrisConfig
    {
        uint32_t maxActiveFragments = 500;
        uint32_t maxSpawnsPerFrame = 5;
        float defaultLifetime = 10.0f;
        float fadeOutDuration = 1.5f;
        uint32_t maxSpawnQueueSize = 200;
        // VK-1952: a piece that never comes to rest (it rolls, floats, falls out of the world, or got no body) counts
        // as at rest after this many seconds, and fades when its lifetime is over too.
        float maxMovingTime = 30.0f;
    };

    struct FragmentSpawnRequest
    {
        glm::vec3 position{0.0f};
        glm::vec3 rotation{0.0f};
        glm::vec3 scale{1.0f};
        asset::AssetRef fractureAssetRef;
        MaterialData sourceMaterial;
        float mass = 1.0f;
        float lifetime = 10.0f;
        glm::vec3 impulse{0.0f};
        uint64_t sourceEntityId = ~0ULL;
        uint32_t fragmentIndex = 0;
        asset::AssetRef collisionAudioRef;
    };

    class DebrisManager
    {
    public:
        // Pooled fragments kept for reuse, over all fracture meshes.
        static constexpr uint32_t maxPooledFragments = 100;

        explicit DebrisManager(DebrisConfig config = {});

        // Queues the fragments. What the queue has no room for is dropped, counted and logged once per call (VK-1844).
        void requestSpawn(std::vector<FragmentSpawnRequest> fragments);
        // cameraPosition: world space, what budget eviction measures from (VK-1849). nullopt while no camera is known:
        // every fragment then counts as equally far, so the oldest goes first.
        void update(float deltaTime, uint32_t frameNumber, const std::optional<glm::vec3>& cameraPosition);
        void reset();
        // VK-1828: after a scene clear, which already destroyed every fragment: drops the pooled ids and the queued
        // spawns, deletes nothing.
        void forgetSceneEntities();
        uint32_t getActiveCount() const;

        const DebrisConfig& getConfig() const { return config; }
        uint32_t getPooledCount() const { return static_cast<uint32_t>(pool.size()); }
        const std::deque<FragmentSpawnRequest>& getPendingSpawns() const { return spawnQueue; }
        // Since the last reset() or forgetSceneEntities().
        uint32_t getDroppedSpawns() const { return droppedSpawns; }

    private:
        DebrisConfig config;
        destruction::FragmentPool pool;
        std::deque<FragmentSpawnRequest> spawnQueue;
        uint32_t activeCount = 0;
        uint32_t droppedSpawns = 0;

        void processPendingSpawns(uint32_t frameNumber);
        void updateLifecycles(float deltaTime, const std::optional<glm::vec3>& cameraPosition);
        // Makes room for what is over the budget and for the queued spawns (VK-1849).
        void enforceBudget();
        void updateFadeOuts(float deltaTime);
        void spawnSingleFragment(const FragmentSpawnRequest& request, uint32_t frameNumber);
        EntityHandle createFragmentEntity(const FragmentSpawnRequest& request, uint32_t frameNumber);
        // VK-1833: starts a fragment's life, for a new entity and a reused pooled one alike.
        void initFragmentComponent(components::FragmentComponent& fragment, const FragmentSpawnRequest& request,
                                   uint32_t frameNumber) const;

        struct EvictionCandidate
        {
            entt::entity entity;
            bool moving;
            float distanceToCamera;
            uint32_t spawnFrame;
        };
        std::vector<EvictionCandidate> collectEvictionCandidates() const;
    };
}
