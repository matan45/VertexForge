#pragma once

#include <Jolt/Jolt.h>
#include <Jolt/Skeleton/Skeleton.h>
#include <Jolt/Skeleton/SkeletonPose.h>
#include <Jolt/Core/Reference.h>
#include "resource/Types.hpp"
#include "types/PhysicsAnimationTypes.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <vector>
#include <string>
#include <unordered_map>

namespace core::physics
{
    struct SkeletonConversionResult
    {
        JPH::Ref<JPH::Skeleton> physicsSkeleton;
        std::vector<int> physicsToAnimBoneIndex;
        std::unordered_map<int, int> animToPhysicsBoneIndex;

        bool isValid() const { return physicsSkeleton != nullptr && !physicsToAnimBoneIndex.empty(); }
    };

    class PhysicsSkeletonConverter
    {
    public:
        static SkeletonConversionResult convertToPhysicsSkeleton(
            const resource::SkeletonData& skeletonData,
            const types::PhysicsAnimationConfig& config);

        static JPH::Ref<JPH::Skeleton> convertFullSkeleton(
            const resource::SkeletonData& skeletonData);

        // VK-1883, VK-1884: the ragdoll pose that stands on the bones. boneWorlds: one world transform per animation bone
        // (::physics::boneWorldTransforms). Joints are relative to rootOffset and hold no scale, as Jolt needs.
        static JPH::SkeletonPose buildWorldPose(
            const JPH::Skeleton* physicsSkeleton,
            const std::vector<glm::mat4>& boneWorlds,
            const std::vector<int>& physicsToAnimBoneIndex,
            const glm::vec3& rootOffset);

        // VK-1876: the palette that draws the character at its ragdoll (::physics::ragdollPalette). animatedPalette places the
        // bones without a body.
        static std::vector<glm::mat4> ragdollPoseToSkinningMatrices(
            const JPH::SkeletonPose& ragdollPose,
            const SkeletonConversionResult& conversion,
            const resource::SkeletonData& skeletonData,
            const std::vector<glm::mat4>& animatedPalette,
            const glm::mat4& entityWorld);

        static glm::mat4 toGlmMat4(const JPH::Mat44& m);
        static JPH::Mat44 toJoltMat44(const glm::mat4& m);
    };
}
