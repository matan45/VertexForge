#include "print/Log.hpp"
#include "PhysicsPlayModeHandler.hpp"
#include "../SceneSubtreeUtils.hpp"
#include "../scene/OceanService.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../events/scene/SceneManagementEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "components/ControllerComponents.hpp"
#include "math/TransformUtils.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "threading/JobSystem.hpp"
#include <glm/gtc/quaternion.hpp>
#include <future>
#include <unordered_map>

namespace services
{
    PhysicsPlayModeHandler::PhysicsPlayModeHandler(IPhysicsProvider* physicsProvider)
        : physicsProvider(physicsProvider)
        , arrivals([](const entt::registry& registry, entt::entity entity)
                   {
                       return registry.any_of<components::VehicleComponent, components::PhysicsAnimationComponent,
                                              components::ControllerComponent>(entity);
                   })
    {
    }

    PhysicsPlayModeHandler::~PhysicsPlayModeHandler()
    {
        unsubscribeFromEvents();
    }

    void PhysicsPlayModeHandler::subscribeToEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        editorModeChangedToken = dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& notification)
            {
                onEditorModeChanged(notification.previousMode, notification.currentMode);
            });

        rigidBodyAddedToken = dispatcher.subscribe<::events::physics::RigidBodyAddedNotification>(
            [this](const ::events::physics::RigidBodyAddedNotification& notification)
            {
                if (physicsActive.load())
                {
                    activePhysicsBodies.insert(notification.entity);
                }
            });

        rigidBodyRemovedToken = dispatcher.subscribe<::events::physics::RigidBodyRemovedNotification>(
            [this](const ::events::physics::RigidBodyRemovedNotification& notification)
            {
                activePhysicsBodies.erase(notification.entity);
                activeVehicleEntities.erase(notification.entity);
            });

        arrivals.subscribe();

        sceneLoadedToken = dispatcher.subscribe<::events::scene::SceneLoadedNotification>(
            [this](const ::events::scene::SceneLoadedNotification&) { sceneArrived = physicsActive.load(); });

        additiveSceneLoadedToken = dispatcher.subscribe<::events::scene::AdditiveSceneLoadedNotification>(
            [this](const ::events::scene::AdditiveSceneLoadedNotification& loaded)
            {
                const entt::entity root = internal::fromHandle(loaded.rootEntity);
                if (!physicsActive.load() || !scene::EntityRegistry::getRegistry().valid(root))
                    return;

                for (const EntityHandle handle : internal::collectSubtreeHandles(scene::Entity(root)))
                {
                    ::events::physics::CreatePhysicsBodyCommand command;
                    command.entity = handle;
                    ::events::EventDispatcher::instance().execute(command);
                }
            });

        sceneClearedToken = dispatcher.subscribe<::events::scene::SceneClearedNotification>(
            [this](const ::events::scene::SceneClearedNotification&)
            {
                if (physicsActive.load() && physicsProvider)
                    releaseAll();
            });

        // VK-1437: tear down provider-side physics state when an entity is deleted or streamed out during Play.
        // EntityDeletedNotification fires per-entity for the whole subtree before removal, so deleting a
        // prefab root cleans up every descendant ragdoll. destroyPhysicsAnimation is idempotent.
        entityDeletedToken = dispatcher.subscribe<::events::scene::EntityDeletedNotification>(
            [this](const ::events::scene::EntityDeletedNotification& notification)
            {
                if (!physicsActive.load() || !physicsProvider)
                {
                    return;
                }

                rootMotionLastSyncPos.erase(notification.entity);

                if (activePhysicsAnimationEntities.erase(notification.entity) > 0 ||
                    physicsProvider->hasPhysicsAnimation(notification.entity))
                {
                    physicsProvider->destroyPhysicsAnimation(notification.entity);
                }

                if (activeVehicleEntities.erase(notification.entity) > 0 ||
                    physicsProvider->hasVehicle(notification.entity))
                {
                    physicsProvider->destroyVehicle(notification.entity);
                }

                if (activeCharacterControllers.erase(notification.entity) > 0 ||
                    physicsProvider->hasCharacterController(notification.entity))
                {
                    physicsProvider->removeCharacterController(notification.entity);
                }
            });
    }

    void PhysicsPlayModeHandler::unsubscribeFromEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        if (editorModeChangedToken.isValid())
        {
            dispatcher.unsubscribe(editorModeChangedToken);
            editorModeChangedToken = {};
        }
        if (rigidBodyAddedToken.isValid())
        {
            dispatcher.unsubscribe(rigidBodyAddedToken);
            rigidBodyAddedToken = {};
        }
        if (rigidBodyRemovedToken.isValid())
        {
            dispatcher.unsubscribe(rigidBodyRemovedToken);
            rigidBodyRemovedToken = {};
        }
        if (entityDeletedToken.isValid())
        {
            dispatcher.unsubscribe(entityDeletedToken);
            entityDeletedToken = {};
        }
        if (sceneLoadedToken.isValid())
        {
            dispatcher.unsubscribe(sceneLoadedToken);
            sceneLoadedToken = {};
        }
        if (additiveSceneLoadedToken.isValid())
        {
            dispatcher.unsubscribe(additiveSceneLoadedToken);
            additiveSceneLoadedToken = {};
        }
        if (sceneClearedToken.isValid())
        {
            dispatcher.unsubscribe(sceneClearedToken);
            sceneClearedToken = {};
        }
        arrivals.unsubscribe();
    }

    void PhysicsPlayModeHandler::onEditorModeChanged(EditorMode previousMode, EditorMode currentMode)
    {
        if (previousMode == EditorMode::Edit && currentMode == EditorMode::Play)
        {
            enterPlayMode();
        }
        else if (previousMode == EditorMode::Play && currentMode == EditorMode::Edit)
        {
            exitPlayMode();
        }
    }

    void PhysicsPlayModeHandler::exitPlayMode()
    {
        if (!physicsProvider)
        {
            return;
        }

        arrivals.end();
        releaseAll();
        physicsProvider->setPostStepCallback(nullptr);
        physicsActive = false;

        vfLogInfo("Physics play mode stopped");
    }

    void PhysicsPlayModeHandler::releaseAll()
    {
        cleanupPhysicsAnimations();
        cleanupCharacterControllers();
        cleanupVehicles();

        if (oceanService)
        {
            oceanService->clearBuoyancyTracking();
        }

        for (const auto& handle : activePhysicsBodies)
        {
            physicsProvider->removeRigidBody(handle);
        }

        activePhysicsBodies.clear();
        rootMotionLastSyncPos.clear();
    }

    void PhysicsPlayModeHandler::update(float deltaTime)
    {
        kickUpdate(deltaTime);
        syncUpdate(deltaTime);
    }

    void PhysicsPlayModeHandler::kickUpdate(float deltaTime)
    {
        if (!physicsActive.load() || !physicsProvider)
        {
            return;
        }

        if (sceneArrived.exchange(false))
            createSceneBodies();
        startArrivals();

        if (oceanService)
        {
            oceanService->updateBuoyancy();
        }

        physicsProvider->kickPhysicsStep(deltaTime);
    }

    void PhysicsPlayModeHandler::syncUpdate(float deltaTime)
    {
        if (!physicsActive.load() || !physicsProvider)
        {
            return;
        }

        physicsProvider->syncPhysicsStep();
        physicsProvider->updatePhysicsAnimations(deltaTime);
        syncTransformsFromPhysics();

        // Publish water enter/exit recorded during kickUpdate — must run on the main
        // thread because script listeners react to these notifications.
        if (oceanService)
        {
            oceanService->flushWaterEvents();
        }
    }

    void PhysicsPlayModeHandler::syncTransformsFromPhysics()
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        for (const auto& handle : activePhysicsBodies)
        {
            auto entity = internal::fromHandle(handle);

            if (!registry.valid(entity))
                continue;

            if (!registry.all_of<components::RigidBodyComponent>(entity))
                continue;

            const auto& rigidBody = registry.get<components::RigidBodyComponent>(entity);
            if (rigidBody.type == components::RigidBodyType::Static)
                continue;

            if (registry.all_of<components::AnimatorComponent>(entity))
            {
                const auto& animComp = registry.get<components::AnimatorComponent>(entity);
                if (animComp.applyRootMotion)
                {
                    syncRootMotionEntity(handle);
                    continue;
                }
            }

            syncStandardPhysicsEntity(handle);
        }

    }

    void PhysicsPlayModeHandler::syncRootMotionEntity(EntityHandle handle)
    {
        auto entity = internal::fromHandle(handle);
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& transform = registry.get<components::TransformComponent>(entity);

        glm::vec3 physPos = physicsProvider->getPosition(handle);

        auto it = rootMotionLastSyncPos.find(handle);
        if (it != rootMotionLastSyncPos.end())
        {
            glm::vec3 physicsDelta = physPos - it->second;
            transform.position += physicsDelta;
        }

        rootMotionLastSyncPos[handle] = transform.position;
        physicsProvider->setPosition(handle, transform.position);

        physicsProvider->setRotation(handle, math::quatFromEulerDegrees(transform.rotation));

        transform.isDirty = true;
    }

    void PhysicsPlayModeHandler::syncStandardPhysicsEntity(EntityHandle handle)
    {
        auto entity = internal::fromHandle(handle);
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& transform = registry.get<components::TransformComponent>(entity);
        const auto& rigidBody = registry.get<components::RigidBodyComponent>(entity);

        auto snapshot = physicsProvider->getInterpolatedTransform(handle);

        bool allPositionFrozen = rigidBody.freezePositionX && rigidBody.freezePositionY && rigidBody.freezePositionZ;
        bool allRotationFrozen = rigidBody.freezeRotationX && rigidBody.freezeRotationY && rigidBody.freezeRotationZ;

        if (!allPositionFrozen)
        {
            glm::vec3 physPos = snapshot.position;

            if (rigidBody.freezePositionX) physPos.x = transform.position.x;
            if (rigidBody.freezePositionY) physPos.y = transform.position.y;
            if (rigidBody.freezePositionZ) physPos.z = transform.position.z;

            transform.position = physPos;
        }

        if (!allRotationFrozen)
        {
            // VK-1890: written in getMatrix's order, or the mesh would be drawn turned away from its body.
            transform.rotation = math::eulerDegreesFromQuat(snapshot.rotation, transform.rotation);
        }

        transform.isDirty = true;
    }

    void PhysicsPlayModeHandler::startArrivals()
    {
        const std::vector<EntityHandle> starting = arrivals.take();
        if (starting.empty())
            return;

        initializeVehiclesFor(starting);
        initializePhysicsAnimationsFor(starting);
        initializeCharacterControllersFor(starting);
    }

    void PhysicsPlayModeHandler::cleanupVehicles()
    {
        if (!physicsProvider) return;

        for (const auto& handle : activeVehicleEntities)
            physicsProvider->destroyVehicle(handle);

        activeVehicleEntities.clear();
    }

    void PhysicsPlayModeHandler::initializeVehiclesFor(const std::vector<EntityHandle>& candidates)
    {
        if (!physicsProvider)
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        size_t createdCount = 0;

        for (const auto& handle : candidates)
        {
            if (activeVehicleEntities.contains(handle))
                continue;

            entt::entity entity = internal::fromHandle(handle);
            if (!registry.valid(entity) ||
                !registry.all_of<components::VehicleComponent, components::TransformComponent>(entity))
            {
                continue;
            }

            if (!physicsProvider->hasRigidBody(handle))
                continue;

            // One that a script has made for it by now keeps its input.
            const auto& vehicle = registry.get<components::VehicleComponent>(entity);
            if (physicsProvider->hasVehicle(handle) || physicsProvider->createVehicle(handle, vehicle.config))
            {
                activeVehicleEntities.insert(handle);
                ++createdCount;
            }
            else
            {
                const std::string entityName = registry.all_of<components::NameComponent>(entity)
                    ? registry.get<components::NameComponent>(entity).name : "Unknown";
                vfLogWarning("Failed to create vehicle for entity '{}'", entityName);
            }
        }

        if (createdCount > 0)
        {
            vfLogInfo("Initialized {} vehicle entities", createdCount);
        }
    }

    void PhysicsPlayModeHandler::initializePhysicsAnimationsFor(const std::vector<EntityHandle>& candidates)
    {
        if (!physicsProvider)
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();

        // Pre-load all skeleton data in parallel (I/O heavy)
        struct PhysAnimEntry
        {
            entt::entity entity;
            EntityHandle handle;
            std::string meshPath;
        };

        std::vector<PhysAnimEntry> entries;
        for (const auto& handle : candidates)
        {
            // createPhysicsAnimation is NOT idempotent — never re-init an entity that already has state
            // (avoids a duplicate ragdoll and skips redundant skeleton I/O on mid-Play re-fire).
            if (activePhysicsAnimationEntities.contains(handle))
                continue;

            entt::entity entity = internal::fromHandle(handle);
            if (!registry.valid(entity) ||
                !registry.all_of<components::PhysicsAnimationComponent,
                                 components::MeshComponent,
                                 components::TransformComponent>(entity))
                continue;

            const auto& meshComp = registry.get<components::MeshComponent>(entity);
            if (!meshComp.meshRef.isValid() || !meshComp.animatorRef.isValid())
                continue;
            entries.push_back({entity, handle, meshComp.meshRef.resolve()});
        }

        if (entries.empty())
        {
            return;
        }

        // Phase 1: parallel skeleton loading, each file once
        std::unordered_map<std::string, std::shared_future<std::shared_ptr<resource::SkeletonData>>> skeletons;

        for (const auto& entry : entries)
        {
            const auto [skeleton, isNew] = skeletons.try_emplace(entry.meshPath);
            if (!isNew)
                continue;
            skeleton->second = threading::JobSystem::instance().submit(
                [meshPath = entry.meshPath]() -> std::shared_ptr<resource::SkeletonData>
                {
                    auto stream = resource::MeshStreamResource::openStream(meshPath);
                    if (!stream || !stream->hasSkeletonData())
                        return nullptr;

                    auto skeletonData = std::make_shared<resource::SkeletonData>();
                    if (!stream->readSkeleton(*skeletonData) || skeletonData->bones.empty())
                        return nullptr;

                    return skeletonData;
                }, threading::JobPriority::NORMAL
            ).share();
        }

        // Phase 2: sequential physics provider calls
        size_t createdCount = 0;
        for (size_t i = 0; i < entries.size(); ++i)
        {
            const auto skeletonData = skeletons.at(entries[i].meshPath).get();
            if (!skeletonData)
                continue;

            entt::entity entity = entries[i].entity;
            EntityHandle handle = entries[i].handle;
            auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(entity);

            bool created = physicsProvider->createPhysicsAnimation(handle, physAnimComp.config, *skeletonData);

            if (!created)
            {
                std::string entityName = "Unknown";
                if (registry.all_of<components::NameComponent>(entity))
                {
                    entityName = registry.get<components::NameComponent>(entity).name;
                }
                vfLogWarning("Failed to create physics animation for entity '{}'", entityName);
                continue;
            }

            // VK-1877: an animated character has no bone bodies. It starts there, and any other default is a normal
            // mode change, which places the bodies on the pose and suspends the gameplay collider.
            physAnimComp.currentMode = types::PhysicsAnimationMode::Animated;
            physicsProvider->setPhysicsAnimationMode(handle, physAnimComp.config.defaultMode);

            physAnimComp.isInitialized = true;
            activePhysicsAnimationEntities.insert(handle);
            ++createdCount;
        }

        if (createdCount > 0)
        {
            vfLogInfo("Initialized {} physics animation entities", createdCount);
        }
    }

    void PhysicsPlayModeHandler::cleanupPhysicsAnimations()
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        for (const auto& handle : activePhysicsAnimationEntities)
        {
            physicsProvider->destroyPhysicsAnimation(handle);

            auto entity = internal::fromHandle(handle);
            if (registry.valid(entity) && registry.all_of<components::PhysicsAnimationComponent>(entity))
            {
                auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(entity);
                physAnimComp.isInitialized = false;
                physAnimComp.currentMode = types::PhysicsAnimationMode::Animated;
                physAnimComp.overrideBoneMatrices.clear();
                physAnimComp.transitionProgress = 0.0f;
            }
        }

        activePhysicsAnimationEntities.clear();
    }

    void PhysicsPlayModeHandler::initializeCharacterControllersFor(const std::vector<EntityHandle>& candidates)
    {
        if (!physicsProvider) return;

        auto& registry = scene::EntityRegistry::getRegistry();
        size_t createdCount = 0;

        for (const auto& handle : candidates)
        {
            const entt::entity entity = internal::fromHandle(handle);
            if (!registry.valid(entity) ||
                !registry.all_of<components::ControllerComponent, components::TransformComponent,
                                 components::ColliderComponent>(entity) ||
                activeCharacterControllers.contains(handle) || physicsProvider->hasCharacterController(handle))
                continue;

            auto& controller = registry.get<components::ControllerComponent>(entity);
            const auto& transform = registry.get<components::TransformComponent>(entity);
            const auto& collider = registry.get<components::ColliderComponent>(entity);

            IPhysicsProvider::CharacterControllerInfo info;
            info.shape = collider.shape;
            info.size = collider.size;
            info.maxSlopeAngle = controller.maxSlopeAngle;
            info.stepHeight = controller.stepHeight;
            info.collisionLayer = collider.collisionLayer;

            const glm::quat rotQuat = math::quatFromEulerDegrees(transform.rotation);

            if (physicsProvider->addCharacterController(handle, info, transform.position, rotQuat))
            {
                activeCharacterControllers.insert(handle);
                ++createdCount;

                controller.isGrounded = false;
                controller.currentVelocity = glm::vec3(0.0f);
                controller.currentSpeed = 0.0f;
                controller.verticalVelocity = 0.0f;
                controller.locomotionState = "Idle";
                controller.characterControllerActive = true;
            }
        }

        if (createdCount > 0)
        {
            vfLogInfo("Initialized {} character controllers", createdCount);
        }
    }

    void PhysicsPlayModeHandler::cleanupCharacterControllers()
    {
        if (!physicsProvider) return;

        auto& registry = scene::EntityRegistry::getRegistry();

        for (const auto& handle : activeCharacterControllers)
        {
            physicsProvider->removeCharacterController(handle);

            auto entity = internal::fromHandle(handle);
            if (registry.valid(entity) && registry.all_of<components::ControllerComponent>(entity))
            {
                auto& controller = registry.get<components::ControllerComponent>(entity);
                controller.characterControllerActive = false;
                controller.isGrounded = false;
                controller.currentVelocity = glm::vec3(0.0f);
                controller.currentSpeed = 0.0f;
                controller.verticalVelocity = 0.0f;
                controller.locomotionState = "Idle";
            }
        }

        activeCharacterControllers.clear();
    }
}
