#pragma once

#include "AnimationExport.hpp"
#include "animator/BlendTreeTypes.hpp"
#include "animator/AnimatorTypes.hpp"
#include "AnimationEvaluator.hpp"
#include "AnimationBlender.hpp"
#include "resource/Types.hpp"
#include <vector>
#include <functional>
#include <glm/glm.hpp>

namespace animation
{
    using AnimationLoadCallback = std::function<const resource::AnimationData*(const std::string& path)>;

    struct RetargetContext;

    class VF_ANIMATION_API BlendTreeEvaluator
    {
    public:
        std::vector<glm::mat4> evaluate(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float stateTime,
            const AnimationLoadCallback& loadCallback,
            const RetargetContext* retarget = nullptr) const;

        std::vector<glm::mat4> evaluate(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float stateTime,
            const AnimationLoadCallback& loadCallback,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget = nullptr) const;

        // VK-1838: the root position evaluate(..., outRootPosition, ...) reports, without the pose: the same
        // weights, the same entries skipped, and each contributing clip's root sampled alone. True when evaluate()
        // would return a pose; false leaves outRootPosition untouched, as evaluate() does when no entry contributes.
        bool sampleRootPosition(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float stateTime,
            const AnimationLoadCallback& loadCallback,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget = nullptr) const;

    private:
        // The tree's weights for the current parameters, shared by evaluate() and sampleRootPosition() (VK-1838).
        std::vector<float> computeWeights(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params) const;

        std::vector<float> compute1DWeights(
            const animator::BlendTreeData& blendTree,
            float paramValue) const;

        std::vector<float> compute2DWeights(
            const animator::BlendTreeData& blendTree,
            float paramX, float paramY) const;

        std::vector<glm::mat4> evaluateAndBlend(
            const animator::BlendTreeData& blendTree,
            const std::vector<float>& weights,
            const resource::SkeletonData& skeleton,
            float stateTime,
            const AnimationLoadCallback& loadCallback,
            bool trackRootMotion,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget) const;
    };
}
