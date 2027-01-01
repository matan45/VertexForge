#pragma once

#include "EntityHandle.hpp"
#include <asset/AssetRef.hpp>
#include <components/DestructionComponents.hpp>
#include <glm/glm.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// VK-1844: what the destruction service answers to GetDestructionStateQuery.
namespace services
{
    struct DestructibleState
    {
        EntityHandle entity;
        std::string name;
        float currentHealth = 0.0f;
        float maxHealth = 0.0f;
        float destructionThreshold = 0.0f;
        bool isDestroyed = false;
        asset::AssetRef fractureAssetRef;
        uint32_t maxFragments = 0; // 0: every piece of the fracture mesh
    };

    struct FragmentStateInfo
    {
        EntityHandle entity;
        std::string name;
        uint64_t sourceEntityId = ~0ULL; // the broken entity; it is deleted when it breaks
        std::string sourceName;          // empty: no longer known
        uint32_t fragmentIndex = 0;
        components::FragmentState state = components::FragmentState::Active;
        asset::AssetRef meshRef;
        int32_t submeshIndex = -1;
        asset::AssetRef materialRef;
        uint32_t spawnFrame = 0;
        float elapsed = 0.0f;
        float sleepTime = 0.0f;
        float lifetime = 0.0f;
        float fadeProgress = 0.0f;
        float distanceToCamera = 0.0f;
        glm::vec3 position{0.0f}; // world space
    };

    // A broken entity that still has pieces waiting in the spawn queue.
    struct QueuedSourceState
    {
        uint64_t sourceEntityId = ~0ULL;
        std::string sourceName;
        uint32_t queued = 0;
    };

    struct DestructionBudgets
    {
        uint32_t maxActiveFragments = 0;
        uint32_t maxSpawnsPerFrame = 0;
        uint32_t maxQueuedSpawns = 0;
        uint32_t maxPooledFragments = 0;
        uint32_t maxFragmentsPerEntity = 0;
        uint32_t maxQueuedExplosions = 0;
        float fadeOutSeconds = 0.0f;
    };

    struct DestructionStateData
    {
        uint32_t frame = 0; // destruction updates since Play or the last scene load
        std::optional<glm::vec3> cameraPosition;
        DestructionBudgets budgets;
        uint32_t pooled = 0;
        uint32_t spawnQueueLength = 0;
        uint32_t droppedSpawns = 0; // pieces lost to a full spawn queue since Play or the last scene load
        uint32_t queuedExplosions = 0;
        uint32_t queuedPropagations = 0;
        std::vector<QueuedSourceState> queuedSources; // in the order their pieces will spawn
        std::vector<DestructibleState> destructibles;
        std::vector<FragmentStateInfo> fragments;
    };
}
