#pragma once

#include "providers/physics/IPhysicsProvider.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace physics_test
{
    using namespace services;

    // Remembers which entity has a body, a vehicle, a physics animation or a character controller, and how often each
    // was made. Nothing moves. As in PhysicsWorld, a vehicle and a ragdoll go with the body of their entity.
    struct FakePhysicsProvider : IPhysicsProvider
    {
        struct Kind
        {
            std::unordered_set<uint64_t> live;
            std::unordered_map<uint64_t, int> made;

            bool add(EntityHandle entity)
            {
                ++made[entity.id];
                return live.insert(entity.id).second;
            }
            void remove(EntityHandle entity) { live.erase(entity.id); }
            bool has(EntityHandle entity) const { return live.contains(entity.id); }
            int timesMade(EntityHandle entity) const
            {
                const auto it = made.find(entity.id);
                return it == made.end() ? 0 : it->second;
            }
        };

        Kind bodies;
        Kind vehicles;
        Kind ragdolls;
        Kind characters;

        bool isInitialized() const override { return true; }

        void addRigidBody(EntityHandle entity, const RigidBodyData&, const ColliderData&) override
        {
            bodies.add(entity);
        }
        void removeRigidBody(EntityHandle entity) override
        {
            vehicles.remove(entity);
            ragdolls.remove(entity);
            bodies.remove(entity);
        }
        bool hasRigidBody(EntityHandle entity) const override { return bodies.has(entity); }
        void addCollider(EntityHandle entity, const ColliderData&) override { bodies.add(entity); }
        void removeCollider(EntityHandle entity) override { bodies.remove(entity); }

        bool createVehicle(EntityHandle entity, const types::VehicleConfig&) override { return vehicles.add(entity); }
        void destroyVehicle(EntityHandle entity) override { vehicles.remove(entity); }
        bool hasVehicle(EntityHandle entity) const override { return vehicles.has(entity); }

        bool createPhysicsAnimation(EntityHandle entity, const types::PhysicsAnimationConfig&,
                                    const resource::SkeletonData&) override
        {
            return ragdolls.add(entity);
        }
        void destroyPhysicsAnimation(EntityHandle entity) override { ragdolls.remove(entity); }
        bool hasPhysicsAnimation(EntityHandle entity) const override { return ragdolls.has(entity); }

        bool addCharacterController(EntityHandle entity, const CharacterControllerInfo&, const glm::vec3&,
                                    const glm::quat&) override
        {
            return characters.add(entity);
        }
        void removeCharacterController(EntityHandle entity) override { characters.remove(entity); }
        bool hasCharacterController(EntityHandle entity) const override { return characters.has(entity); }

        // The rest does nothing.
        bool init() override { return true; }
        void cleanUp() override {}
        void update(float) override {}
        void setPostStepCallback(std::function<void(float)>) override {}
        void kickPhysicsStep(float) override {}
        void syncPhysicsStep() override {}
        float getInterpolationAlpha() const override { return {}; }
        PhysicsTransformSnapshot getInterpolatedTransform(EntityHandle) const override { return {}; }
        int getPhysicsStepsTaken() const override { return {}; }
        float getFixedTimestep() const override { return {}; }
        void setGravity(const glm::vec3&) override {}
        glm::vec3 getGravity() const override { return {}; }
        std::optional<RigidBodyData> getRigidBody(EntityHandle) const override { return {}; }
        void setVehicleInput(EntityHandle, float, float, float, float) override {}
        std::vector<types::WheelState> getVehicleWheelStates(EntityHandle) const override { return {}; }
        std::optional<types::WheelState> getVehicleWheelState(EntityHandle, int) const override { return {}; }
        void applyForce(EntityHandle, const glm::vec3&) override {}
        void applyForceAtPosition(EntityHandle, const glm::vec3&, const glm::vec3&) override {}
        void applyImpulse(EntityHandle, const glm::vec3&) override {}
        void applyTorque(EntityHandle, const glm::vec3&) override {}
        void setLinearVelocity(EntityHandle, const glm::vec3&) override {}
        glm::vec3 getLinearVelocity(EntityHandle) const override { return {}; }
        void setAngularVelocity(EntityHandle, const glm::vec3&) override {}
        glm::vec3 getAngularVelocity(EntityHandle) const override { return {}; }
        bool isBodySleeping(EntityHandle) const override { return {}; }
        glm::vec3 getPosition(EntityHandle) const override { return {}; }
        glm::quat getRotation(EntityHandle) const override { return {}; }
        void setPosition(EntityHandle, const glm::vec3&) override {}
        void setRotation(EntityHandle, const glm::quat&) override {}
        RaycastHit raycast(const glm::vec3&, const glm::vec3&, float, uint16_t) override { return {}; }
        std::vector<RaycastHit> raycastAll(const glm::vec3&, const glm::vec3&, float, uint16_t) override { return {}; }
        bool isOverlapping(EntityHandle, EntityHandle) const override { return {}; }
        std::vector<EntityHandle> overlapSphere(const glm::vec3&, float, uint16_t) const override { return {}; }
        std::vector<EntityHandle> overlapBox(const glm::vec3&, const glm::vec3&, const glm::quat&,
                                             uint16_t) const override { return {}; }
        std::vector<EntityHandle> overlapCapsule(const glm::vec3&, float, float, const glm::quat&,
                                                 uint16_t) const override { return {}; }
        void applySettings(const types::PhysicsSettings&) override {}
        types::PhysicsSettings getCurrentSettings() const override { return {}; }
        void addTerrainCollider(EntityHandle, const std::vector<TerrainTileColliderInfo>&) override {}
        void removeTerrainCollider(EntityHandle) override {}
        void rebuildTerrainTileCollider(EntityHandle, const TerrainTileColliderInfo&) override {}
        bool hasTerrainCollider(EntityHandle) const override { return {}; }
        void addTerrainTileCollider(EntityHandle, const TerrainTileColliderInfo&) override {}
        void removeTerrainTileCollider(EntityHandle, int32_t, int32_t) override {}
        void setTerrainColliderMaterial(EntityHandle, float, float, uint32_t) override {}
        void submitAsyncTerrainTileCollider(EntityHandle, const TerrainTileColliderInfo&, float) override {}
        void updatePhysicsColliderStreaming(const glm::vec3&) override {}
        void setPhysicsColliderStreamConfig(float, int, float, float, float) override {}
        PhysicsColliderStreamConfigDTO getPhysicsColliderStreamConfig() const override { return {}; }
        void addCaveTileCollider(EntityHandle, const CaveTileColliderInfo&) override {}
        void removeCaveTileCollider(EntityHandle, int32_t, int32_t) override {}
        void rebuildCaveTileCollider(EntityHandle, const CaveTileColliderInfo&) override {}
        void addVegetationTileColliders(int32_t, int32_t, const std::vector<VegetationColliderInstance>&) override {}
        void removeVegetationTileColliders(int32_t, int32_t) override {}
        void removeAllVegetationColliders() override {}
        uint32_t createFoliageStaticBody(const FoliageColliderDesc&) override { return {}; }
        void destroyFoliageStaticBody(uint32_t) override {}
        void addWaterSensorBody(EntityHandle, const glm::vec3&, const glm::vec3&) override {}
        void removeWaterSensorBody(EntityHandle) override {}
        bool hasWaterSensorBody(EntityHandle) const override { return {}; }
        bool isRagdollActive(EntityHandle) const override { return {}; }
        void applyRagdollImpulse(EntityHandle, const glm::vec3&) override {}
        void applyRagdollBoneImpulse(EntityHandle, int, const glm::vec3&) override {}
        void updatePhysicsAnimations(float) override {}
        void setPhysicsAnimationMode(EntityHandle, types::PhysicsAnimationMode) override {}
        void setBoneMotorStrength(EntityHandle, const std::string&, float) override {}
        void setGlobalMotorStrength(EntityHandle, float) override {}
        void applyHitReaction(EntityHandle, const std::string&, const glm::vec3&, float) override {}
        bool isRagdollSettled(EntityHandle) const override { return {}; }
        CharacterUpdateResult updateCharacterController(EntityHandle, const glm::vec3&, float) override { return {}; }
        bool isCharacterGrounded(EntityHandle) const override { return {}; }
        glm::vec3 getCharacterPosition(EntityHandle) const override { return {}; }
        glm::vec3 getCharacterVelocity(EntityHandle) const override { return {}; }
        void setCharacterPosition(EntityHandle, const glm::vec3&) override {}
    };
}
