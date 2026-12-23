#pragma once

#include "AnimationExport.hpp"
#include "animator/BlendTreeTypes.hpp"
#include "animator/AnimatorTypes.hpp"
#include "AnimationEvaluator.hpp"
#include "AnimationBlender.hpp"
#include "resource/Types.hpp"
#include <cstddef>
#include <unordered_map>
#include <vector>
#include <functional>
#include <glm/glm.hpp>

namespace animation
{
    using AnimationLoadCallback = std::function<const resource::AnimationData*(const std::string& path)>;

    struct RetargetContext;

    // One clip of a blend tree's current pose, with its share of it (VK-1853).
    struct ClipContribution
    {
        uint32_t entry = 0;
        float weight = 0.0f; // normalized over the contributing entries
        const resource::AnimationData* clip = nullptr;
    };

#pragma warning(push)
#pragma warning(disable: 4251)
    // VK-1852: one evaluator per contributing blend-tree entry, kept between evaluations so a steady tree loads no
    // clip. Before, one evaluator reloaded every contributing clip on every evaluation. An entry index only says
    // where to look: acquire() checks what the evaluator holds, so one cache may serve one tree after another. It
    // belongs to one end of one state machine and is never used by two threads at once.
    class VF_ANIMATION_API BlendTreeClipCache
    {
    public:
        // Drops the evaluators of entries the tree does not have.
        void beginEvaluation(size_t entryCount);
        // The entry's evaluator, holding this clip. The reference stays valid until the entry is released.
        AnimationEvaluator& acquire(size_t entry, const resource::AnimationData& clip,
                                    const resource::SkeletonData& skeleton, const RetargetContext* retarget);
        // The entry no longer contributes: frees its tables (tens of KB for a full skeleton).
        void release(size_t entry);
        void clear();
        [[nodiscard]] size_t size() const { return evaluators.size(); }

    private:
        std::unordered_map<size_t, AnimationEvaluator> evaluators;
    };
#pragma warning(pop)

    class VF_ANIMATION_API BlendTreeEvaluator
    {
    public:
        // phase (VK-1875): the fraction of a cycle played, shared by every clip, so clips of different lengths stay in
        // step. weightedDuration() is the length of that cycle.
        // cache (VK-1852): the clip evaluators kept from the last evaluation; null loads every clip afresh. The
        // result is the same.
        std::vector<glm::mat4> evaluate(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float phase,
            const AnimationLoadCallback& loadCallback,
            const RetargetContext* retarget = nullptr,
            BlendTreeClipCache* cache = nullptr) const;

        std::vector<glm::mat4> evaluate(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float phase,
            const AnimationLoadCallback& loadCallback,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget = nullptr,
            BlendTreeClipCache* cache = nullptr) const;

        // VK-1838: the root position evaluate(..., outRootPosition, ...) reports, without the pose: the same
        // weights, the same entries skipped, and each contributing clip's root sampled alone. True when evaluate()
        // would return a pose; false leaves outRootPosition untouched, as evaluate() does when no entry contributes.
        bool sampleRootPosition(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const resource::SkeletonData& skeleton,
            float phase,
            const AnimationLoadCallback& loadCallback,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget = nullptr,
            BlendTreeClipCache* cache = nullptr) const;

        // VK-1853: the clips evaluate() would blend for these parameters, by the same rules, without evaluating any.
        void collectContributions(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const AnimationLoadCallback& loadCallback,
            std::vector<ClipContribution>& out) const;

        // VK-1875: the length in seconds of the tree's cycle for these parameters: the contributing clips' lengths by
        // weight. A clip of zero length (a still pose) has no cycle and does not count. 0 when nothing contributes.
        [[nodiscard]] float weightedDuration(
            const animator::BlendTreeData& blendTree,
            const animator::AnimatorRuntimeParameters& params,
            const AnimationLoadCallback& loadCallback) const;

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
            float phase,
            const AnimationLoadCallback& loadCallback,
            bool trackRootMotion,
            glm::vec3& outRootPosition,
            const RetargetContext* retarget,
            BlendTreeClipCache* cache) const;
    };
}
