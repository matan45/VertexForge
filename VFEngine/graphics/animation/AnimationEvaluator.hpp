#pragma once

#include "AnimationExport.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include "resource/Types.hpp"
#include "BoneLOD.hpp"
#include <cstdint>
#include <vector>
#include <string>
#include <unordered_map>

namespace animation
{
    struct RetargetContext;

    struct EvaluatedBone
    {
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 scale{1.0f};
        glm::mat4 localTransform{1.0f};
        glm::mat4 worldTransform{1.0f};
        glm::vec3 skinnedPosition{0.0f};
    };

#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_ANIMATION_API AnimationEvaluator
    {
    private:
        const resource::AnimationData* animationData = nullptr;
        const resource::SkeletonData* skeletonData = nullptr;
        // When set, animationData is the SOURCE clip and skeletonData is the TARGET
        // skeleton; per-bone sampling is remapped source -> target (VK-910).
        // Null = native (no retargeting), behaves byte-for-byte as before.
        const RetargetContext* retarget = nullptr;
        std::unordered_map<std::string, size_t> boneNameToChannelIndex;
        // Per target bone, the source channel index resolved once at loadAnimation
        // (-1 = unmapped or source bone absent from this clip). Only used when retarget != null.
        std::vector<int> retargetChannelIndex;
        mutable std::vector<EvaluatedBone> evaluatedBones;
        std::vector<glm::mat4> computedLocalBindPoses;

        mutable std::vector<size_t> positionKeyHints;
        mutable std::vector<size_t> rotationKeyHints;
        mutable std::vector<size_t> scalingKeyHints;

        // The shallowest bone whose channel has more than one position key, or -1 (native clips only: a retargeted
        // one takes its root from the context). Fixed by the load, so it is searched once there (VK-1852).
        int rootMotionBone = -1;

    public:
        AnimationEvaluator() = default;
        ~AnimationEvaluator() = default;

        void loadAnimation(const resource::AnimationData& animation, const resource::SkeletonData& skeleton,
                           const RetargetContext* retargetContext = nullptr);

        // VK-1852: loadAnimation() only when the evaluator does not already hold exactly this (isLoadedFor). True when
        // it loaded. What a skipped load would have reset are the key-frame hints, which only speed up the search. A
        // caller that changed the clip or skeleton object in place must call loadAnimation().
        bool ensureLoaded(const resource::AnimationData& animation, const resource::SkeletonData& skeleton,
                          const RetargetContext* retargetContext = nullptr);

        // Every loadAnimation() of the process, on any thread: lets a test see that a steady state loads nothing.
        [[nodiscard]] static uint64_t getTotalLoadCount();

        void clear();

        std::vector<glm::mat4> evaluatePose(float timeInTicks) const;
        std::vector<glm::mat4> evaluatePose(float timeInTicks, glm::vec3& outRootPosition) const;
        void evaluateLocalPose(float timeInTicks) const;
        void evaluateLocalPose(float timeInTicks, glm::vec3& outRootPosition) const;
        std::vector<glm::mat4> evaluatePoseLOD(float timeInTicks, const BoneLODSet& activeBones) const;

        const std::vector<EvaluatedBone>& getEvaluatedBones() const { return evaluatedBones; }

        bool isLoaded() const { return animationData != nullptr && skeletonData != nullptr && !skeletonData->bones.empty(); }

        // VK-1838: whether loadAnimation(animation, skeleton, retargetContext) would load exactly what this evaluator
        // holds: the same clip and skeleton objects and the same effective retarget context. Compares addresses, so
        // those objects must stay alive and unchanged while an evaluator points at them.
        bool isLoadedFor(const resource::AnimationData& animation, const resource::SkeletonData& skeleton,
                         const RetargetContext* retargetContext = nullptr) const;

        // VK-1838: the root position evaluateLocalPose(timeInTicks, outRootPosition) reports, sampled from the root
        // motion bone alone; no other bone is evaluated and getEvaluatedBones() is untouched. False exactly when
        // evaluateLocalPose() fails, and outRootPosition is then untouched (evaluateLocalPose() reports zero).
        bool sampleRootPosition(float timeInTicks, glm::vec3& outRootPosition) const;

        float secondsToTicks(float seconds) const;

    private:
        glm::vec3 interpolatePosition(const resource::BoneAnimation& channel, float time, size_t channelIndex) const;
        glm::quat interpolateRotation(const resource::BoneAnimation& channel, float time, size_t channelIndex) const;
        glm::vec3 interpolateScale(const resource::BoneAnimation& channel, float time, size_t channelIndex) const;

        template <typename KeyType>
        size_t findKeyframeIndex(const std::vector<KeyType>& keys, float time, size_t& hint) const;

        void buildBoneToChannelMap();

        bool evaluateLocalPoseInternal(float timeInTicks, glm::vec3* outRootPosition) const;

        // Shared by evaluateLocalPoseInternal and sampleRootPosition, so both apply one rule (VK-1838).
        // evaluableBoneCount: the bones a local pose covers, 0 when nothing can be evaluated.
        size_t evaluableBoneCount() const;
        // Requires a loaded clip: wraps the time into the clip's duration.
        float wrapToClip(float timeInTicks) const;
        // The search behind rootMotionBone.
        int findRootMotionBone(size_t boneCount) const;
        std::vector<glm::mat4> composeEvaluatedPalette() const;

        // Retarget sampling for target bone i -> local TRS (used only when retarget != null).
        void sampleRetargetedLocal(size_t i, float timeInTicks,
                                   glm::vec3& outPos, glm::quat& outRot, glm::vec3& outScale) const;
    };
#pragma warning(pop)

    // VK-1441: build the final skinning palette from per-bone LOCAL transforms by running ONE
    // hierarchy pass then globalInverse * world * inverseBindPose. Mirrors evaluatePose()'s tail
    // (AnimationEvaluator.cpp). Used by the local-space blend paths (cross-fade / blend trees) so a
    // child bone stays attached to its parent during a blend instead of stretching/shearing.
    VF_ANIMATION_API std::vector<glm::mat4> composeSkinningPalette(
        const std::vector<glm::mat4>& localTransforms,
        const resource::SkeletonData& skeleton);
}
