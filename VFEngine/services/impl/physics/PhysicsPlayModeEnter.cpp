#include "print/Log.hpp"
#include "PhysicsPlayModeHandler.hpp"
#include "PhysicsBodyBuilder.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "components/ControllerComponents.hpp"
#include "math/TransformUtils.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "threading/JobSystem.hpp"
#include <glm/gtc/quaternion.hpp>

namespace services
{
    void PhysicsPlayModeHandler::enterPlayMode()
    {
        if (!physicsProvider || !physicsProvider->isInitialized())
        {
            vfLogWarning("Physics provider not available, skipping physics initialization");
            return;
        }

        createSceneBodies();
        arrivals.begin();

        if (scriptFixedUpdateCallback)
        {
            physicsProvider->setPostStepCallback([this](float fixedDt)
            {
                scriptFixedUpdateCallback(fixedDt);
            });
        }

        sceneArrived = false;
        physicsActive = true;
        vfLogInfo("Physics play mode started with {} bodies", activePhysicsBodies.size());
    }

    void PhysicsPlayModeHandler::createSceneBodies()
    {
        // In a running game a sector or a script may have made some already.
        const bool playing = physicsActive.load();
        const auto hasBody = [this, playing](EntityHandle handle)
        { return playing && physicsProvider->hasRigidBody(handle); };

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::RigidBodyComponent, components::TransformComponent>();

        for (auto entity : view)
        {
            if (scene::isInEditorSandbox(registry, entity))
                continue;

            EntityHandle handle = internal::toHandle(entity);
            if (hasBody(handle))
                continue;

            const auto& rigidBody = view.get<components::RigidBodyComponent>(entity);
            const auto& transform = view.get<components::TransformComponent>(entity);

            RigidBodyData rbData = buildRigidBodyData(rigidBody);

            ColliderData colData;
            if (registry.all_of<components::ColliderComponent>(entity))
            {
                const auto& collider = registry.get<components::ColliderComponent>(entity);
                std::string entityName = registry.all_of<components::NameComponent>(entity)
                    ? registry.get<components::NameComponent>(entity).name : "Unknown";

                std::string validationError = validateCollider(collider, rigidBody, entityName, &registry, entity);
                if (!validationError.empty())
                {
                    vfLogWarning("{} - skipping physics body creation", validationError);
                    continue;
                }
                colData = buildColliderData(collider, entity, registry);
            }
            else
            {
                colData.shape = ColliderData::Shape::Box;
                colData.size = glm::vec3(1.0f);
            }

            applyScaleToCollider(colData, transform.scale);

            physicsProvider->addRigidBody(handle, rbData, colData);
            physicsProvider->setPosition(handle, transform.position);

            physicsProvider->setRotation(handle, math::quatFromEulerDegrees(transform.rotation));
            activePhysicsBodies.insert(handle);

        }

        auto colliderOnlyView = registry.view<components::ColliderComponent, components::TransformComponent>(
            entt::exclude<components::RigidBodyComponent>);

        for (auto entity : colliderOnlyView)
        {
            if (scene::isInEditorSandbox(registry, entity))
                continue;

            EntityHandle handle = internal::toHandle(entity);
            if (hasBody(handle))
                continue;

            const auto& collider = colliderOnlyView.get<components::ColliderComponent>(entity);
            const auto& transform = colliderOnlyView.get<components::TransformComponent>(entity);

            RigidBodyData rbData;
            rbData.type = RigidBodyData::Type::Static;

            ColliderData colData = buildColliderData(collider, entity, registry);
            applyScaleToCollider(colData, transform.scale);

            physicsProvider->addRigidBody(handle, rbData, colData);
            physicsProvider->setPosition(handle, transform.position);

            physicsProvider->setRotation(handle, math::quatFromEulerDegrees(transform.rotation));
            activePhysicsBodies.insert(handle);
        }
    }
}
