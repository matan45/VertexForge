#pragma once

#include "../../data/EntityHandle.hpp"
#include "../../data/EditorMode.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../providers/physics/IPhysicsProvider.hpp"
#include "../common/PlayArrivals.hpp"
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <glm/glm.hpp>

namespace services
{
    class OceanService;

    class PhysicsPlayModeHandler
    {
    private:
        IPhysicsProvider* physicsProvider = nullptr;
        OceanService* oceanService = nullptr;
        std::function<void(float)> scriptFixedUpdateCallback;
        ::events::SubscriptionToken editorModeChangedToken;
        ::events::SubscriptionToken rigidBodyAddedToken;
        ::events::SubscriptionToken rigidBodyRemovedToken;
        ::events::SubscriptionToken entityDeletedToken;
        ::events::SubscriptionToken sceneLoadedToken;
        ::events::SubscriptionToken additiveSceneLoadedToken;
        ::events::SubscriptionToken sceneClearedToken;
        std::unordered_set<EntityHandle, EntityHandle::Hash> activePhysicsBodies;
        std::unordered_set<EntityHandle, EntityHandle::Hash> activeVehicleEntities;
        std::atomic<bool> physicsActive{false};
        std::atomic<bool> sceneArrived{false};
        PlayArrivals arrivals; // vehicles, physics animations, character controllers

        std::unordered_set<EntityHandle, EntityHandle::Hash> activePhysicsAnimationEntities;
        std::unordered_set<EntityHandle, EntityHandle::Hash> activeCharacterControllers;
        std::unordered_map<EntityHandle, glm::vec3, EntityHandle::Hash> rootMotionLastSyncPos;
    public:
        explicit PhysicsPlayModeHandler(IPhysicsProvider* physicsProvider);
        ~PhysicsPlayModeHandler();

        PhysicsPlayModeHandler(const PhysicsPlayModeHandler&) = delete;
        PhysicsPlayModeHandler& operator=(const PhysicsPlayModeHandler&) = delete;

        void setOceanService(OceanService* service) { oceanService = service; }
        void setScriptFixedUpdateCallback(std::function<void(float)> callback) { scriptFixedUpdateCallback = std::move(callback); }

        void subscribeToEvents();
        void unsubscribeFromEvents();

        void update(float deltaTime);
        void kickUpdate(float deltaTime);
        void syncUpdate(float deltaTime);

    private:
        
        void onEditorModeChanged(EditorMode previousMode, EditorMode currentMode);
        void enterPlayMode();
        void exitPlayMode();
        // A prefab's bodies are its script's business (VK-1351), and a sector's come with its entities.
        void createSceneBodies();
        void startArrivals();
        void releaseAll();
        void syncTransformsFromPhysics();
        void syncRootMotionEntity(EntityHandle handle);
        void syncStandardPhysicsEntity(EntityHandle handle);
        void initializeVehiclesFor(const std::vector<EntityHandle>& candidates);
        void cleanupVehicles();
        // VK-1437: skips entities already initialized (createPhysicsAnimation is NOT idempotent) and entities
        // missing the required components.
        void initializePhysicsAnimationsFor(const std::vector<EntityHandle>& candidates);
        void cleanupPhysicsAnimations();
        void initializeCharacterControllersFor(const std::vector<EntityHandle>& candidates);
        void cleanupCharacterControllers();
    };
}
