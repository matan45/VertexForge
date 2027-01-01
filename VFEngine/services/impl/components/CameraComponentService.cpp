#include "CameraComponentService.hpp"
#include "BillboardAutoIcon.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/PrimaryCamera.hpp"
#include "components/Components.hpp"
#include "print/Log.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/project/SceneEvents.hpp"

namespace services {

    CameraComponentService::CameraComponentService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph)
        : sceneGraph(std::move(sceneGraph)) {}

    std::optional<CameraData> CameraComponentService::getCameraData(EntityHandle entity) const {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry)) {
            return std::nullopt;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        if (!sceneEntity.hasComponent<components::CameraComponent>()) {
            return std::nullopt;
        }

        auto& comp = sceneEntity.getComponent<components::CameraComponent>();
        CameraData data;
        data.fieldOfView = comp.fieldOfView;
        data.nearPlane = comp.nearPlane;
        data.farPlane = comp.farPlane;
        data.aspectRatio = comp.aspectRatio;
        data.isPerspective = comp.isPerspective;
        data.isPrimary = comp.isPrimary;
        data.showFrustum = comp.showFrustum;
        data.orthoSize = comp.orthoSize;
        data.cullingMask = comp.cullingMask;

        return data;
    }

    bool CameraComponentService::setCameraData(EntityHandle entity, const CameraData& camera) {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry)) {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        if (!sceneEntity.hasComponent<components::CameraComponent>()) {
            return false;
        }

        auto& comp = sceneEntity.getComponent<components::CameraComponent>();
        comp.fieldOfView = camera.fieldOfView;
        comp.nearPlane = camera.nearPlane;
        comp.farPlane = camera.farPlane;
        comp.aspectRatio = camera.aspectRatio;
        comp.isPerspective = camera.isPerspective;
        comp.showFrustum = camera.showFrustum;
        comp.orthoSize = camera.orthoSize;
        comp.cullingMask = camera.cullingMask;

        // The scene has one primary camera. One that is switched off loses the flag too, or it would take the view back
        // when it is switched on again. A camera of an open prefab takes nothing from the scene, and the scene nothing
        // from it.
        if (camera.isPrimary && !comp.isPrimary && !scene::isInEditorSandbox(registry, internal::fromHandle(entity))) {
            vfLogInfo("[CameraComponentService] Promoting entity {} to primary", entity.id);
            for (auto [other, otherCamera] : registry.view<components::CameraComponent>().each()) {
                if (!otherCamera.isPrimary || scene::isInEditorSandbox(registry, other)) {
                    continue;
                }
                otherCamera.isPrimary = false;
                vfLogInfo("[CameraComponentService] Entity {} is no longer primary", internal::toHandle(other).id);
            }
        }
        comp.isPrimary = camera.isPrimary;

        // Guard updateProjectionMatrix against malformed inputs that would
        // produce NaN/Inf matrices and trip downstream render asserts.
        const bool projectionInputsValid =
            comp.aspectRatio > 0.0f &&
            comp.nearPlane > 0.0f &&
            comp.farPlane > comp.nearPlane &&
            comp.fieldOfView > 0.0f &&
            comp.fieldOfView < 180.0f &&
            comp.orthoSize > 0.0f;
        if (projectionInputsValid) {
            comp.updateProjectionMatrix();
        } else {
            vfLogWarning("[CameraComponentService] Skipping updateProjectionMatrix for entity {}: invalid inputs "
                         "(aspect={}, near={}, far={}, fov={}, ortho={})",
                         entity.id, comp.aspectRatio, comp.nearPlane, comp.farPlane,
                         comp.fieldOfView, comp.orthoSize);
        }

        return true;
    }

    std::optional<EntityHandle> CameraComponentService::getPrimaryCamera() const {
        const entt::entity camera = scene::findGameCamera(scene::EntityRegistry::getRegistry());
        if (camera != entt::null) {
            missingPrimaryCameraLogged.store(false, std::memory_order_relaxed);
            return internal::toHandle(camera);
        }

        // VK-1724: once until a camera shows up again (see missingPrimaryCameraLogged).
        if (!missingPrimaryCameraLogged.exchange(true, std::memory_order_relaxed)) {
            vfLogWarning("[CameraComponentService] getPrimaryCamera() fell through: no active CameraComponent "
                         "in registry (logged once until a camera is found)");
        }
        return std::nullopt;
    }

    bool CameraComponentService::addCameraComponent(EntityHandle entity) {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry)) {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));

        if (!sceneEntity.hasComponent<components::TransformComponent>()) {
            auto& transform = sceneEntity.addComponent<components::TransformComponent>();
            sceneEntity.addOrReplaceComponent<components::WorldTransformComponent>().worldMatrix = transform.getMatrix();
        }
        else if (!sceneEntity.hasComponent<components::WorldTransformComponent>()) {
            auto& transform = sceneEntity.getComponent<components::TransformComponent>();
            sceneEntity.addOrReplaceComponent<components::WorldTransformComponent>().worldMatrix = transform.getMatrix();
        }

        if (!sceneEntity.hasComponent<components::CameraComponent>()) {
            sceneEntity.addComponent<components::CameraComponent>();
            components_helpers::autoAttachBillboard(entity, components::BillboardIconType::Camera);
            return true;
        }

        return false;
    }

    bool CameraComponentService::removeCameraComponent(EntityHandle entity) {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry)) {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        if (sceneEntity.hasComponent<components::CameraComponent>()) {
            sceneEntity.removeComponent<components::CameraComponent>();
            components_helpers::autoDetachBillboard(entity, components::BillboardIconType::Camera);
            return true;
        }

        return false;
    }

    bool CameraComponentService::hasCameraComponent(EntityHandle entity) const {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry)) {
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        return sceneEntity.hasComponent<components::CameraComponent>();
    }

    void CameraComponentService::registerEventHandlers(events::EventDispatcher& dispatcher) {
        dispatcher.registerCommandHandler<events::scene::AddCameraComponentCommand>(
            [this](const events::scene::AddCameraComponentCommand& cmd) {
                return addCameraComponent(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::scene::RemoveCameraComponentCommand>(
            [this](const events::scene::RemoveCameraComponentCommand& cmd) {
                return removeCameraComponent(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::scene::SetCameraDataCommand>(
            [this](const events::scene::SetCameraDataCommand& cmd) {
                return setCameraData(cmd.entity, cmd.cameraData);
            });

        dispatcher.registerQueryHandler<events::scene::GetCameraDataQuery>(
            [this](const events::scene::GetCameraDataQuery& query) {
                return getCameraData(query.entity);
            });

        dispatcher.registerQueryHandler<events::scene::HasCameraComponentQuery>(
            [this](const events::scene::HasCameraComponentQuery& query) {
                return hasCameraComponent(query.entity);
            });

        dispatcher.registerQueryHandler<events::scene::GetPrimaryCameraQuery>(
            [this](const events::scene::GetPrimaryCameraQuery&) {
                return getPrimaryCamera();
            });
    }

}
