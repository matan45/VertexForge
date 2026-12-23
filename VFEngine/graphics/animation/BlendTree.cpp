#include "BlendTree.hpp"
#include "RetargetContext.hpp"
#include "PlayheadMath.hpp"
#include <algorithm>
#include <cmath>

namespace animation
{
    namespace
    {
        // The rules evaluateAndBlend() and sampleRootPosition() share (VK-1838), so a follower's root motion
        // matches the full path's.

        // No weights given: every entry weighs the same.
        std::vector<float> weightsOrUniform(const std::vector<float>& weightsIn, size_t entryCount)
        {
            std::vector<float> weights = weightsIn;
            if (weights.empty())
            {
                weights.resize(entryCount, 1.0f / static_cast<float>(entryCount));
            }
            return weights;
        }

        // An entry contributes when its weight is above 0.001 and its clip reference is valid and loads.
        const resource::AnimationData* contributingClip(const animator::BlendTreeEntry& entry, float weight,
                                                        const AnimationLoadCallback& loadCallback)
        {
            if (weight <= 0.001f || !entry.animationRef.isValid())
                return nullptr;
            return loadCallback(entry.animationRef.resolve());
        }

        void normalizeActiveWeights(std::vector<float>& activeWeights)
        {
            float totalW = 0.0f;
            for (float w : activeWeights)
                totalW += w;
            if (totalW > 0.0001f)
            {
                for (float& w : activeWeights)
                    w /= totalW;
            }
        }

        // Two or more contributing sources: their roots weighted by the normalized active weights.
        glm::vec3 weightedRootPosition(const std::vector<glm::vec3>& rootPositions,
                                       const std::vector<float>& activeWeights)
        {
            glm::vec3 rootPosition(0.0f);
            for (size_t i = 0; i < rootPositions.size(); ++i)
                rootPosition += rootPositions[i] * activeWeights[i];
            return rootPosition;
        }
    }

    void BlendTreeClipCache::beginEvaluation(size_t entryCount)
    {
        std::erase_if(evaluators, [entryCount](const auto& slot) { return slot.first >= entryCount; });
    }

    AnimationEvaluator& BlendTreeClipCache::acquire(size_t entry, const resource::AnimationData& clip,
                                                    const resource::SkeletonData& skeleton,
                                                    const RetargetContext* retarget)
    {
        AnimationEvaluator& evaluator = evaluators[entry];
        evaluator.ensureLoaded(clip, skeleton, retarget);
        return evaluator;
    }

    void BlendTreeClipCache::release(size_t entry)
    {
        evaluators.erase(entry);
    }

    void BlendTreeClipCache::clear()
    {
        evaluators.clear();
    }

    std::vector<float> BlendTreeEvaluator::computeWeights(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params) const
    {
        if (blendTree.type == animator::BlendTreeType::BlendTree1D)
        {
            float paramValue = params.getFloat(blendTree.parameterName);
            return compute1DWeights(blendTree, paramValue);
        }

        float paramX = params.getFloat(blendTree.parameterName);
        float paramY = params.getFloat(blendTree.parameterNameY);
        return compute2DWeights(blendTree, paramX, paramY);
    }

    std::vector<glm::mat4> BlendTreeEvaluator::evaluate(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params,
        const resource::SkeletonData& skeleton,
        float phase,
        const AnimationLoadCallback& loadCallback,
        const RetargetContext* retarget,
        BlendTreeClipCache* cache) const
    {
        const std::vector<float> weights = computeWeights(blendTree, params);

        glm::vec3 unused;
        return evaluateAndBlend(blendTree, weights, skeleton, phase, loadCallback, false, unused, retarget, cache);
    }

    std::vector<glm::mat4> BlendTreeEvaluator::evaluate(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params,
        const resource::SkeletonData& skeleton,
        float phase,
        const AnimationLoadCallback& loadCallback,
        glm::vec3& outRootPosition,
        const RetargetContext* retarget,
        BlendTreeClipCache* cache) const
    {
        const std::vector<float> weights = computeWeights(blendTree, params);

        return evaluateAndBlend(blendTree, weights, skeleton, phase, loadCallback, true, outRootPosition, retarget,
                                cache);
    }

    bool BlendTreeEvaluator::sampleRootPosition(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params,
        const resource::SkeletonData& skeleton,
        float phase,
        const AnimationLoadCallback& loadCallback,
        glm::vec3& outRootPosition,
        const RetargetContext* retarget,
        BlendTreeClipCache* cache) const
    {
        // VK-1838: the root half of evaluateAndBlend() with trackRootMotion, step for step.
        const auto& entries = blendTree.entries;
        size_t n = entries.size();

        BlendTreeClipCache localCache;
        BlendTreeClipCache& clips = cache ? *cache : localCache;
        clips.beginEvaluation(n);

        if (n == 0)
            return false;

        const std::vector<float> weights = weightsOrUniform(computeWeights(blendTree, params), n);

        std::vector<float> activeWeights;
        std::vector<glm::vec3> rootPositions;

        for (size_t i = 0; i < n && i < weights.size(); ++i)
        {
            const resource::AnimationData* animData = contributingClip(entries[i], weights[i], loadCallback);
            if (!animData)
            {
                clips.release(i);
                continue;
            }

            const AnimationEvaluator& evaluator = clips.acquire(i, *animData, skeleton, retarget);
            const float timeInTicks = phase * animData->duration;

            // evaluateAndBlend() skips a source whose evaluator holds no bones, which is exactly when the local
            // pose (and so this sample) fails.
            glm::vec3 rootPos;
            if (!evaluator.sampleRootPosition(timeInTicks, rootPos))
                continue;
            rootPositions.push_back(rootPos);
            activeWeights.push_back(weights[i]);
        }

        if (rootPositions.empty())
            return false;

        if (rootPositions.size() == 1)
        {
            outRootPosition = rootPositions[0];
            return true;
        }

        normalizeActiveWeights(activeWeights);
        outRootPosition = weightedRootPosition(rootPositions, activeWeights);
        return true;
    }

    void BlendTreeEvaluator::collectContributions(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params,
        const AnimationLoadCallback& loadCallback,
        std::vector<ClipContribution>& out) const
    {
        out.clear();
        const auto& entries = blendTree.entries;
        const size_t n = entries.size();
        if (n == 0)
            return;

        const std::vector<float> weights = weightsOrUniform(computeWeights(blendTree, params), n);

        std::vector<float> activeWeights;
        for (size_t i = 0; i < n && i < weights.size(); ++i)
        {
            const resource::AnimationData* clip = contributingClip(entries[i], weights[i], loadCallback);
            if (!clip)
                continue;
            out.push_back({static_cast<uint32_t>(i), 0.0f, clip});
            activeWeights.push_back(weights[i]);
        }

        normalizeActiveWeights(activeWeights);
        for (size_t i = 0; i < out.size(); ++i)
            out[i].weight = activeWeights[i];
    }

    float BlendTreeEvaluator::weightedDuration(
        const animator::BlendTreeData& blendTree,
        const animator::AnimatorRuntimeParameters& params,
        const AnimationLoadCallback& loadCallback) const
    {
        std::vector<ClipContribution> contributions;
        collectContributions(blendTree, params, loadCallback, contributions);

        float seconds = 0.0f;
        float weight = 0.0f;
        for (const ClipContribution& contribution : contributions)
        {
            if (!(contribution.clip->duration > 0.0f))
                continue;
            seconds += contribution.weight * clipSeconds(*contribution.clip);
            weight += contribution.weight;
        }
        return weight > 0.0f ? seconds / weight : 0.0f;
    }

    std::vector<float> BlendTreeEvaluator::compute1DWeights(
        const animator::BlendTreeData& blendTree,
        float paramValue) const
    {
        const auto& entries = blendTree.entries;
        size_t n = entries.size();
        std::vector<float> weights(n, 0.0f);

        if (n == 0)
            return weights;
        if (n == 1)
        {
            weights[0] = 1.0f;
            return weights;
        }

        // Build sorted index by threshold
        std::vector<size_t> sorted(n);
        for (size_t i = 0; i < n; ++i)
            sorted[i] = i;
        std::sort(sorted.begin(), sorted.end(), [&entries](size_t a, size_t b) {
            return entries[a].threshold < entries[b].threshold;
        });

        // Clamp to range
        float minT = entries[sorted.front()].threshold;
        float maxT = entries[sorted.back()].threshold;
        paramValue = std::clamp(paramValue, minT, maxT);

        // Find neighboring entries
        if (paramValue <= entries[sorted[0]].threshold)
        {
            weights[sorted[0]] = 1.0f;
            return weights;
        }
        if (paramValue >= entries[sorted[n - 1]].threshold)
        {
            weights[sorted[n - 1]] = 1.0f;
            return weights;
        }

        for (size_t i = 0; i < n - 1; ++i)
        {
            size_t lo = sorted[i];
            size_t hi = sorted[i + 1];

            if (paramValue >= entries[lo].threshold && paramValue <= entries[hi].threshold)
            {
                float range = entries[hi].threshold - entries[lo].threshold;
                if (range < 0.0001f)
                {
                    weights[lo] = 0.5f;
                    weights[hi] = 0.5f;
                }
                else
                {
                    float t = (paramValue - entries[lo].threshold) / range;
                    weights[lo] = 1.0f - t;
                    weights[hi] = t;
                }
                return weights;
            }
        }

        weights[sorted[0]] = 1.0f;
        return weights;
    }

    std::vector<float> BlendTreeEvaluator::compute2DWeights(
        const animator::BlendTreeData& blendTree,
        float paramX, float paramY) const
    {
        const auto& entries = blendTree.entries;
        size_t n = entries.size();
        std::vector<float> weights(n, 0.0f);

        if (n == 0)
            return weights;
        if (n == 1)
        {
            weights[0] = 1.0f;
            return weights;
        }

        float minX = entries[0].position.x, maxX = entries[0].position.x;
        float minY = entries[0].position.y, maxY = entries[0].position.y;
        for (size_t i = 1; i < n; ++i)
        {
            minX = std::min(minX, entries[i].position.x);
            maxX = std::max(maxX, entries[i].position.x);
            minY = std::min(minY, entries[i].position.y);
            maxY = std::max(maxY, entries[i].position.y);
        }
        paramX = std::clamp(paramX, minX, maxX);
        paramY = std::clamp(paramY, minY, maxY);

        glm::vec2 point(paramX, paramY);

        float totalWeight = 0.0f;
        for (size_t i = 0; i < n; ++i)
        {
            float minInfluence = std::numeric_limits<float>::max();

            for (size_t j = 0; j < n; ++j)
            {
                if (i == j)
                    continue;

                glm::vec2 pi = entries[i].position;
                glm::vec2 pj = entries[j].position;
                glm::vec2 diff = pj - pi;
                float dSq = glm::dot(diff, diff);

                if (dSq < 0.0001f)
                    continue;

                float influence = 1.0f - glm::dot(point - pi, diff) / dSq;
                influence = std::clamp(influence, 0.0f, 1.0f);
                minInfluence = std::min(minInfluence, influence);
            }

            if (minInfluence == std::numeric_limits<float>::max())
                minInfluence = 1.0f;

            weights[i] = minInfluence;
            totalWeight += minInfluence;
        }

        // Normalize
        if (totalWeight > 0.0001f)
        {
            for (float& w : weights)
                w /= totalWeight;
        }

        return weights;
    }

    std::vector<glm::mat4> BlendTreeEvaluator::evaluateAndBlend(
        const animator::BlendTreeData& blendTree,
        const std::vector<float>& weightsIn,
        const resource::SkeletonData& skeleton,
        float phase,
        const AnimationLoadCallback& loadCallback,
        bool trackRootMotion,
        glm::vec3& outRootPosition,
        const RetargetContext* retarget,
        BlendTreeClipCache* cache) const
    {
        const auto& entries = blendTree.entries;
        size_t n = entries.size();

        BlendTreeClipCache localCache;
        BlendTreeClipCache& clips = cache ? *cache : localCache;
        clips.beginEvaluation(n);

        if (n == 0)
            return {};

        // Use provided weights or default to uniform
        const std::vector<float> weights = weightsOrUniform(weightsIn, n);

        // VK-1441: snapshot each source's per-bone LOCAL TRS so the N-way blend happens in local
        // space (blendLocalNPoses takes the sources as one array).
        std::vector<std::vector<EvaluatedBone>> localSources;
        std::vector<float> activeWeights;
        std::vector<glm::vec3> rootPositions;

        for (size_t i = 0; i < n && i < weights.size(); ++i)
        {
            const resource::AnimationData* animData = contributingClip(entries[i], weights[i], loadCallback);
            if (!animData)
            {
                clips.release(i);
                continue;
            }

            const AnimationEvaluator& evaluator = clips.acquire(i, *animData, skeleton, retarget);
            const float timeInTicks = phase * animData->duration;

            if (trackRootMotion)
            {
                glm::vec3 rootPos;
                evaluator.evaluateLocalPose(timeInTicks, rootPos);
                if (evaluator.getEvaluatedBones().empty())
                    continue;
                rootPositions.push_back(rootPos);
            }
            else
            {
                evaluator.evaluateLocalPose(timeInTicks);
                if (evaluator.getEvaluatedBones().empty())
                    continue;
            }
            localSources.push_back(evaluator.getEvaluatedBones());
            activeWeights.push_back(weights[i]);
        }

        if (localSources.empty())
            return {};

        auto composeSource = [&skeleton](const std::vector<EvaluatedBone>& source)
        {
            std::vector<glm::mat4> locals;
            locals.reserve(source.size());
            for (const auto& bone : source)
                locals.push_back(bone.localTransform);
            return composeSkinningPalette(locals, skeleton);
        };

        if (localSources.size() == 1)
        {
            if (trackRootMotion && !rootPositions.empty())
                outRootPosition = rootPositions[0];
            return composeSource(localSources[0]);
        }

        // Normalize active weights
        normalizeActiveWeights(activeWeights);

        // Blend root positions
        if (trackRootMotion)
            outRootPosition = weightedRootPosition(rootPositions, activeWeights);

        return AnimationBlender::blendLocalNPoses(localSources, activeWeights, skeleton);
    }
}
