#pragma once

#include "../EventTypes.hpp"
#include "../../interfaces/physics/IPhysicsService.hpp"
#include "../../data/EntityHandle.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cstdint>
#include <string>
#include <vector>
#include <optional>

namespace events::physics {

    struct SetGravityCommand : ::events::ICommand<void> {
        glm::vec3 gravity;
        std::string_view getName() const override { return "SetGravity"; }
    };

    struct AddRigidBodyCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        services::RigidBodyData rigidBody;
        services::ColliderData collider;
        std::string_view getName() const override { return "AddRigidBody"; }
    };

    struct RemoveRigidBodyCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "RemoveRigidBody"; }
    };

    struct AddColliderCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        services::ColliderData collider;
        std::string_view getName() const override { return "AddCollider"; }
    };

    struct RemoveColliderCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "RemoveCollider"; }
    };

    // Build a real physics body from an entity's already-configured Collider (+ optional
    // RigidBody) component, positioned at the entity's current transform. Lets scripts spawn
    // a pickable/collidable body for an entity created at runtime. (VK-1351)
    struct CreatePhysicsBodyCommand : ::events::ICommand<bool> {
        services::EntityHandle entity;
        bool rebuild = false;   // true = tear down an existing body first, then re-create
        std::string_view getName() const override { return "CreatePhysicsBody"; }
    };

    // VK-1867: rebuild every live body whose convex or triangle-mesh collider comes from this mesh file.
    // submeshIndex >= 0 skips colliders of the other submeshes. Returns the number of rebuilt bodies.
    struct RebuildBodiesUsingMeshCommand : ::events::ICommand<uint32_t> {
        std::string meshPath;
        int32_t submeshIndex = -1;
        std::string_view getName() const override { return "RebuildBodiesUsingMesh"; }
    };

    // Tear down an entity's physics body without removing its ECS components. (VK-1351)
    struct DestroyPhysicsBodyCommand : ::events::ICommand<bool> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "DestroyPhysicsBody"; }
    };

    struct CreateVehicleCommand : ::events::ICommand<bool> {
        services::EntityHandle entity;
        bool rebuild = false;
        std::string_view getName() const override { return "CreateVehicle"; }
    };

    struct DestroyVehicleCommand : ::events::ICommand<bool> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "DestroyVehicle"; }
    };

    struct SetVehicleInputCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        float throttle = 0.0f;
        float steer = 0.0f;
        float brake = 0.0f;
        float handbrake = 0.0f;
        std::string_view getName() const override { return "SetVehicleInput"; }
    };

    // Create a static Jolt height-field body from raw height samples (square
    // row-major sampleCount x sampleCount grid of absolute Y heights). Reuses the
    // terrain-tile collider machinery; tileX/tileZ key multiple fields per entity.
    struct CreateHeightFieldBodyCommand : ::events::ICommand<bool> {
        services::EntityHandle entity;
        int32_t tileX = 0;
        int32_t tileZ = 0;
        mutable std::vector<float> heightSamples;
        uint32_t sampleCount = 0;
        glm::vec3 worldOrigin{0.0f};
        float vertexSpacing = 1.0f;
        float friction = 0.5f;
        float restitution = 0.0f;
        uint8_t collisionLayer = 0;
        std::string_view getName() const override { return "CreateHeightFieldBody"; }
    };

    struct DestroyHeightFieldBodyCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        int32_t tileX = 0;
        int32_t tileZ = 0;
        std::string_view getName() const override { return "DestroyHeightFieldBody"; }
    };

    struct ApplyForceCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 force;
        std::string_view getName() const override { return "ApplyForce"; }
    };

    struct ApplyForceAtPositionCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 force;
        glm::vec3 position;
        std::string_view getName() const override { return "ApplyForceAtPosition"; }
    };

    struct ApplyImpulseCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 impulse;
        std::string_view getName() const override { return "ApplyImpulse"; }
    };

    struct ApplyTorqueCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 torque;
        std::string_view getName() const override { return "ApplyTorque"; }
    };

    struct SetLinearVelocityCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 velocity;
        std::string_view getName() const override { return "SetLinearVelocity"; }
    };

    struct SetAngularVelocityCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 velocity;
        std::string_view getName() const override { return "SetAngularVelocity"; }
    };

    struct SetPhysicsPositionCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 position;
        std::string_view getName() const override { return "SetPhysicsPosition"; }
    };

    struct SetPhysicsRotationCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::quat rotation;
        std::string_view getName() const override { return "SetPhysicsRotation"; }
    };

    struct GetGravityQuery : ::events::IQuery<glm::vec3> {
        std::string_view getName() const override { return "GetGravity"; }
    };

    struct HasRigidBodyQuery : ::events::IQuery<bool> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "HasRigidBody"; }
    };

    struct GetRigidBodyQuery : ::events::IQuery<std::optional<services::RigidBodyData>> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetRigidBody"; }
    };

    struct GetLinearVelocityQuery : ::events::IQuery<glm::vec3> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetLinearVelocity"; }
    };

    struct GetAngularVelocityQuery : ::events::IQuery<glm::vec3> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetAngularVelocity"; }
    };

    struct GetPhysicsPositionQuery : ::events::IQuery<glm::vec3> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetPhysicsPosition"; }
    };

    struct GetPhysicsRotationQuery : ::events::IQuery<glm::quat> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetPhysicsRotation"; }
    };

    struct RaycastQuery : ::events::IQuery<services::RaycastHit> {
        glm::vec3 origin;
        glm::vec3 direction;
        float maxDistance;
        uint16_t layerMask = 0xFFFF;
        std::string_view getName() const override { return "Raycast"; }
    };

    struct RaycastAllQuery : ::events::IQuery<std::vector<services::RaycastHit>> {
        glm::vec3 origin;
        glm::vec3 direction;
        float maxDistance;
        uint16_t layerMask = 0xFFFF;
        std::string_view getName() const override { return "RaycastAll"; }
    };

    struct IsOverlappingQuery : ::events::IQuery<bool> {
        services::EntityHandle entityA;
        services::EntityHandle entityB;
        std::string_view getName() const override { return "IsOverlapping"; }
    };

    struct OverlapSphereQuery : ::events::IQuery<std::vector<services::EntityHandle>> {
        glm::vec3 center;
        float radius = 0.0f;
        uint16_t layerMask = 0xFFFF;
        std::string_view getName() const override { return "OverlapSphere"; }
    };

    struct OverlapBoxQuery : ::events::IQuery<std::vector<services::EntityHandle>> {
        glm::vec3 center;
        glm::vec3 halfExtents{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        uint16_t layerMask = 0xFFFF;
        std::string_view getName() const override { return "OverlapBox"; }
    };

    struct OverlapCapsuleQuery : ::events::IQuery<std::vector<services::EntityHandle>> {
        glm::vec3 center;
        float halfHeight = 0.0f;
        float radius = 0.0f;
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        uint16_t layerMask = 0xFFFF;
        std::string_view getName() const override { return "OverlapCapsule"; }
    };

    struct GetMassQuery : ::events::IQuery<float> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetMass"; }
    };

    struct GetLinearDampingQuery : ::events::IQuery<float> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetLinearDamping"; }
    };

    struct GetAngularDampingQuery : ::events::IQuery<float> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetAngularDamping"; }
    };

    struct GetBodyTypeQuery : ::events::IQuery<services::RigidBodyData::Type> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetBodyType"; }
    };

    struct IsBodySleepingQuery : ::events::IQuery<bool> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "IsBodySleeping"; }
    };

    struct HasVehicleQuery : ::events::IQuery<bool> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "HasVehicle"; }
    };

    struct GetVehicleWheelStatesQuery : ::events::IQuery<std::vector<types::WheelState>> {
        services::EntityHandle entity;
        std::string_view getName() const override { return "GetVehicleWheelStates"; }
    };

    struct GetVehicleWheelStateQuery : ::events::IQuery<std::optional<types::WheelState>> {
        services::EntityHandle entity;
        int wheelIndex = 0;
        std::string_view getName() const override { return "GetVehicleWheelState"; }
    };

    struct RigidBodyAddedNotification : ::events::INotification {
        services::EntityHandle entity;
        std::string_view getName() const override { return "RigidBodyAdded"; }
    };

    struct RigidBodyRemovedNotification : ::events::INotification {
        services::EntityHandle entity;
        std::string_view getName() const override { return "RigidBodyRemoved"; }
    };

    struct CollisionStartNotification : ::events::INotification {
        services::EntityHandle entityA;
        services::EntityHandle entityB;
        glm::vec3 contactPoint;
        glm::vec3 normal;
        float penetrationDepth;
        std::string_view getName() const override { return "CollisionStart"; }
    };

    struct CollisionEndNotification : ::events::INotification {
        services::EntityHandle entityA;
        services::EntityHandle entityB;
        std::string_view getName() const override { return "CollisionEnd"; }
    };

    struct TriggerEnterNotification : ::events::INotification {
        services::EntityHandle triggerEntity;
        services::EntityHandle otherEntity;
        std::string_view getName() const override { return "TriggerEnter"; }
    };

    struct TriggerExitNotification : ::events::INotification {
        services::EntityHandle triggerEntity;
        services::EntityHandle otherEntity;
        std::string_view getName() const override { return "TriggerExit"; }
    };

    struct AddTerrainColliderCommand : ::events::ICommand<bool> {
        services::EntityHandle terrainEntity;
        std::string_view getName() const override { return "AddTerrainCollider"; }
    };

    struct RemoveTerrainColliderCommand : ::events::ICommand<void> {
        services::EntityHandle terrainEntity;
        std::string_view getName() const override { return "RemoveTerrainCollider"; }
    };

    struct HasTerrainColliderQuery : ::events::IQuery<bool> {
        services::EntityHandle terrainEntity;
        std::string_view getName() const override { return "HasTerrainCollider"; }
    };

    struct PhysicsColliderStreamConfigData
    {
        float memoryBudgetMB = 64.0f;
        int maxCreationsPerFrame = 4;
        float lodDistance0 = 100.0f; // full res
        float lodDistance1 = 300.0f; // half res
        float lodDistance2 = 600.0f; // quarter res
    };

    struct SetPhysicsColliderStreamConfigCommand : ::events::ICommand<> {
        services::EntityHandle terrainEntity;
        float memoryBudgetMB = 64.0f;
        int maxCreationsPerFrame = 4;
        float lodDistance0 = 100.0f;
        float lodDistance1 = 300.0f;
        float lodDistance2 = 600.0f;
        std::string_view getName() const override { return "SetPhysicsColliderStreamConfig"; }
    };

    struct GetPhysicsColliderStreamConfigQuery : ::events::IQuery<PhysicsColliderStreamConfigData> {
        std::string_view getName() const override { return "GetPhysicsColliderStreamConfig"; }
    };

}
