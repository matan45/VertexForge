#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Core/Reference.h>
#include "PhysicsSkeletonConverter.hpp"
#include "resource/Types.hpp"
#include "types/PhysicsAnimationTypes.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <string>

namespace core::physics
{
    struct RagdollBuildResult
    {
        JPH::Ref<JPH::RagdollSettings> settings;
        SkeletonConversionResult skeletonConversion;
        bool success = false;
        std::string errorMessage;
    };

    class RagdollSettingsBuilder
    {
    public:
        // entityWorld: the entity's full world matrix. Its scale places the joints; the bodies hold none.
        static RagdollBuildResult build(
            const types::PhysicsAnimationConfig& config,
            const resource::SkeletonData& skeletonData,
            const glm::mat4& entityWorld);

    private:
        static JPH::Ref<JPH::Shape> createBoneShape(const types::BoneBodyMapping& mapping);

        static JPH::Ref<JPH::SwingTwistConstraintSettings> createJointConstraint(
            const types::JointConstraintLimits* limits,
            const JPH::Mat44& childWorldTransform,
            const JPH::Mat44& parentWorldTransform,
            const JPH::MotorSettings& motorSettings);
    };
}
