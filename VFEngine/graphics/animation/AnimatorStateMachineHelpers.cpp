#include "AnimatorStateMachine.hpp"
#include "AnimationPoseKey.hpp"
#include <cmath>

namespace animation
{
    bool AnimatorStateMachine::loadAnimationForState(uint32_t stateId)
    {
        if (!activeGraph || !animationLoadCallback)
        {
            return false;
        }

        const animator::AnimatorState* animState = activeGraph->findStateById(stateId);
        if (!animState)
        {
            loadedAnimations[stateId] = nullptr;
            return false;
        }

        if (animState->blendTree.has_value())
        {
            if (loadedBlendTreeStates.contains(stateId))
                return true;
            loadBlendTreeAnimations(*animState);
            loadedBlendTreeStates.insert(stateId);
            return true;
        }

        auto it = loadedAnimations.find(stateId);
        if (it != loadedAnimations.end())
        {
            return it->second != nullptr;
        }

        if (!animState->animationRef.isValid())
        {
            loadedAnimations[stateId] = nullptr;
            return false;
        }

        const resource::AnimationData* animData = animationLoadCallback(animState->animationRef.resolve());
        loadedAnimations[stateId] = animData;

        return animData != nullptr;
    }

    void AnimatorStateMachine::loadBlendTreeAnimations(const animator::AnimatorState& animState)
    {
        if (!animState.blendTree.has_value() || !animationLoadCallback)
            return;

        for (const auto& entry : animState.blendTree->entries)
        {
            if (entry.animationRef.isValid())
            {
                animationLoadCallback(entry.animationRef.resolve());
            }
        }
    }

    float AnimatorStateMachine::getAnimationDuration(uint32_t stateId) const
    {
        if (activeGraph)
        {
            const animator::AnimatorState* animState = activeGraph->findStateById(stateId);
            if (animState && animState->blendTree.has_value() && !animState->blendTree->entries.empty())
            {
                for (const auto& entry : animState->blendTree->entries)
                {
                    if (entry.animationRef.isValid() && animationLoadCallback)
                    {
                        const resource::AnimationData* data = animationLoadCallback(entry.animationRef.resolve());
                        if (data)
                        {
                            float tps = data->ticksPerSecond > 0.0f ? data->ticksPerSecond : 24.0f;
                            return data->duration / tps;
                        }
                    }
                }
            }
        }

        auto it = loadedAnimations.find(stateId);
        if (it != loadedAnimations.end() && it->second)
        {
            float tps = it->second->ticksPerSecond > 0.0f ? it->second->ticksPerSecond : 24.0f;
            return it->second->duration / tps;
        }
        return 0.0f;
    }

    bool AnimatorStateMachine::hasBlendTree(uint32_t stateId) const
    {
        if (!activeGraph)
            return false;
        const animator::AnimatorState* animState = activeGraph->findStateById(stateId);
        return animState && animState->blendTree.has_value();
    }

    bool AnimatorStateMachine::appendPoseKey(AnimationPoseKey& key) const
    {
        // A paused machine holds its pose while the others advance.
        if (!initialized || !activeGraph || !skeletonData || !animationLoadCallback || !state.isPlaying || state.isBlending)
            return false;

        const animator::AnimatorState* animState = activeGraph->findStateById(state.currentStateId);
        if (!animState || !key.push(animState->id))
            return false;

        // One word per clip: the entry, its weight step and its phase step.
        const auto pushClip = [&key, this](uint32_t entry, uint32_t weightStep, const resource::AnimationData& clip)
        {
            return key.push((entry << 16) | (weightStep << 8) | posePhaseBucket(clip, state.stateTime));
        };

        // The branches of evaluateStatePose().
        if (!animState->blendTree.has_value())
        {
            const auto it = loadedAnimations.find(animState->id);
            return it != loadedAnimations.end() && it->second && key.push(1u)
                && pushClip(0u, static_cast<uint32_t>(POSE_WEIGHT_STEPS), *it->second);
        }

        std::vector<ClipContribution> contributions;
        blendTreeEvaluator.collectContributions(animState->blendTree.value(), *parameters, animationLoadCallback,
                                                contributions);

        // An entry below half a weight step does not change the pose visibly, but many of them together would.
        float ignoredWeight = 0.0f;
        std::erase_if(contributions, [&ignoredWeight](const ClipContribution& contribution)
        {
            if (std::lround(contribution.weight * POSE_WEIGHT_STEPS) > 0)
                return false;
            ignoredWeight += contribution.weight;
            return true;
        });
        if (contributions.empty() || ignoredWeight > 1.0f / POSE_WEIGHT_STEPS)
            return false;

        // The count keeps this machine's words apart from the next layer's.
        if (!key.push(static_cast<uint32_t>(contributions.size())))
            return false;
        for (const ClipContribution& contribution : contributions)
        {
            const auto weightStep = static_cast<uint32_t>(std::lround(contribution.weight * POSE_WEIGHT_STEPS));
            if (!pushClip(contribution.entry, weightStep, *contribution.clip))
                return false;
        }
        return true;
    }

    std::vector<glm::mat4> AnimatorStateMachine::evaluateBlendTreePose(
        const animator::AnimatorState& animState, float time, BlendTreeClipCache& clips) const
    {
        if (!animState.blendTree.has_value() || !skeletonData || !animationLoadCallback)
            return {};

        return blendTreeEvaluator.evaluate(
            animState.blendTree.value(), *parameters, *skeletonData, time, animationLoadCallback, retargetContext,
            &clips);
    }

    std::vector<glm::mat4> AnimatorStateMachine::evaluateBlendTreePose(
        const animator::AnimatorState& animState, float time, BlendTreeClipCache& clips,
        glm::vec3& outRootPosition) const
    {
        if (!animState.blendTree.has_value() || !skeletonData || !animationLoadCallback)
            return {};

        return blendTreeEvaluator.evaluate(
            animState.blendTree.value(), *parameters, *skeletonData, time, animationLoadCallback, outRootPosition,
            retargetContext, &clips);
    }
}
