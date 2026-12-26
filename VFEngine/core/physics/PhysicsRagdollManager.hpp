#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/SkeletonPose.h>
#include <Jolt/Physics/Body/BodyID.h>
#include "PhysicsSkeletonConverter.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <optional>
#include <unordered_map>
#include <vector>
#include <cstdint>

namespace core::physics
{
    struct PhysicsContext;
    class PhysicsBodyRegistry;
    struct RagdollBuildResult;

    // Where a powered ragdoll's root body is driven, and how hard.
    struct RagdollRootDrive
    {
        JPH::RVec3 position;
        JPH::Quat rotation;
        float strength = 0.0f;
        // An impulse hit the root since the last step: the drive leaves it that one step, then corrects it.
        bool impulsed = false;
    };

    struct RagdollInstanceData
    {
        JPH::Ref<JPH::Ragdoll> ragdoll;
        SkeletonConversionResult skeletonConversion;
        uint32_t collisionGroupId = 0;
        // True only while the ragdoll's bodies+constraints are added to the Jolt physics system.
        // A ragdoll is built (CreateRagdoll) but NOT added until activate/transition; calling
        // RemoveFromPhysicsSystem() on a not-added ragdoll walks invalid constraint indices and
        // crashes, so every removal site must gate on this flag.
        bool inSystem = false;
        std::optional<RagdollRootDrive> rootDrive; // powered ragdoll only
    };

    class PhysicsRagdollManager
    {
    public:
        void init(PhysicsContext* context, PhysicsBodyRegistry* registry);
        void cleanUp();

        bool createRagdoll(uint64_t entityId, const RagdollBuildResult& buildResult);
        void destroyRagdoll(uint64_t entityId);
        // True while the ragdoll's bodies are in the simulation; a ragdoll that is only built is not active.
        bool isRagdollActive(uint64_t entityId) const;
        void activateRagdoll(uint64_t entityId);
        void deactivateRagdoll(uint64_t entityId);
        bool getRagdollPose(uint64_t entityId, JPH::SkeletonPose& outPose) const;
        void applyRagdollImpulse(uint64_t entityId, const glm::vec3& impulse);
        void applyRagdollBoneImpulse(uint64_t entityId, int physicsBoneIndex, const glm::vec3& impulse);

        // Powered ragdoll: drive joint motors toward the target pose. Per-bone strength
        // scales the motor torque limit; <= ~0.01 turns the joint's motors off entirely.
        void driveRagdollToPose(uint64_t entityId, const JPH::SkeletonPose& targetPose,
                                const std::vector<float>& perBoneStrength,
                                const std::vector<float>& perBoneMaxTorque);
        // Sets where the root body is driven: the target pose's root joint. stepRagdollRoots() moves it. A strength
        // <= ~0.01 stops the drive.
        void driveRagdollRoot(uint64_t entityId, const JPH::SkeletonPose& targetPose, float strength);
        // Before every physics step, with that step's length: a velocity made from the frame's delta undershoots below
        // the step rate and overshoots above it (see stepKinematicBones).
        void stepRagdollRoots(float stepDeltaTime);
        // Turn all joint motors and the root drive off (powered ragdoll -> passive ragdoll)
        void setRagdollMotorsOff(uint64_t entityId);
        bool isRagdollBelowVelocityThreshold(uint64_t entityId, float linearThreshold,
                                             float angularThreshold) const;

        bool createKinematicBoneBodies(uint64_t entityId, const RagdollBuildResult& buildResult);
        void destroyKinematicBoneBodies(uint64_t entityId);
        // Sets where the bones go. boneWorldTransforms: one world transform per animation bone
        // (physics::boneWorldTransforms), not skinning matrices. The first call after the bodies are created teleports
        // them there; after later ones stepKinematicBones() moves them, so they push what they hit.
        void updateKinematicBonePoses(uint64_t entityId,
                                       const std::vector<glm::mat4>& boneWorldTransforms,
                                       const std::vector<int>& physicsToAnimBoneIndex);
        // Before every physics step, with that step's length: aims each bone's velocity so the step ends on its target.
        // A velocity made from the frame's delta instead overshoots, and above twice the step rate it diverges.
        void stepKinematicBones(float stepDeltaTime);

        // Puts the ragdoll into the simulation at currentPose, at rest, in place of the kinematic bones.
        void transitionToRagdoll(uint64_t entityId, const JPH::SkeletonPose& currentPose);

    private:
        // Clamp every ragdoll body's linear/angular velocity to a finite maximum (and zero out
        // non-finite values) so an applied impulse can't push a body to escape velocity and NaN
        // the broad phase. Called after impulses; no-op unless the ragdoll is in the system.
        void clampRagdollVelocities(uint64_t entityId);

        PhysicsContext* ctx = nullptr;
        PhysicsBodyRegistry* bodyRegistry = nullptr;

        std::unordered_map<uint64_t, RagdollInstanceData> entityRagdolls;

        struct KinematicBoneTarget
        {
            JPH::BodyID body;
            JPH::RVec3 position;
            JPH::Quat rotation;
        };
        struct KinematicBones
        {
            std::vector<JPH::BodyID> bodies;
            std::vector<KinematicBoneTarget> targets; // empty until the first updateKinematicBonePoses()
        };
        std::unordered_map<uint64_t, KinematicBones> entityBoneBodies;
        uint32_t nextCollisionGroupId = 1;
    };
}
