#include "print/Log.hpp"
#include "AnimatorStateMachine.hpp"
#include <algorithm>

namespace animation
{
    AnimatorStateMachine::AnimatorStateMachine() = default;
    AnimatorStateMachine::~AnimatorStateMachine() = default;

    void AnimatorStateMachine::initialize(const animator::AnimatorData& data, const resource::SkeletonData* skeleton, AnimationLoadCallback loadCallback,
                                          const RetargetContext* retarget)
    {
        animatorData = &data;
        activeGraph = &data.graph;
        skeletonData = skeleton;
        retargetContext = retarget;
        animationLoadCallback = std::move(loadCallback);

        ownedParameters.initializeFromGraph(data.graph);
        parameters = &ownedParameters;

        state = AnimatorStateMachineState{};
        state.currentStateId = data.graph.defaultStateId;
        state.isPlaying = true;

        loadedAnimations.clear();
        loadedBlendTreeStates.clear();
        // VK-1852: the evaluators compare addresses, and a second initialize may bring other data at the same ones.
        currentEvaluators.clear();
        previousEvaluators.clear();

        loadAnimationForState(state.currentStateId);

        initialized = true;

        evaluateCurrentPose();
    }

    void AnimatorStateMachine::initializeFromGraph(const animator::AnimatorGraph& graph, const resource::SkeletonData* skeleton,
                                                    AnimationLoadCallback loadCallback, animator::AnimatorRuntimeParameters* externalParams,
                                                    const RetargetContext* retarget)
    {
        animatorData = nullptr;
        activeGraph = &graph;
        skeletonData = skeleton;
        retargetContext = retarget;
        animationLoadCallback = std::move(loadCallback);

        if (externalParams)
        {
            parameters = externalParams;
        }
        else
        {
            ownedParameters.initializeFromGraph(graph);
            parameters = &ownedParameters;
        }

        state = AnimatorStateMachineState{};
        state.currentStateId = graph.defaultStateId;
        state.isPlaying = true;

        loadedAnimations.clear();
        loadedBlendTreeStates.clear();
        // VK-1852: the evaluators compare addresses, and a second initialize may bring other data at the same ones.
        currentEvaluators.clear();
        previousEvaluators.clear();

        loadAnimationForState(state.currentStateId);

        initialized = true;

        evaluateCurrentPose();
    }

    void AnimatorStateMachine::advanceStateTime(float deltaTime)
    {
        const animator::AnimatorState* currentState = getCurrentAnimatorState();
        if (!currentState)
            return;

        float duration = getAnimationDuration(state.currentStateId);
        if (duration > 0.0f)
        {
            state.previousNormalizedTime = std::fmod(state.stateTime / duration, 1.0f);
        }

        state.stateTime += deltaTime * currentState->playbackSpeed;

        if (duration > 0.0f && !state.isBlending && currentState->loop)
        {
            while (state.stateTime >= duration)
            {
                state.stateTime -= duration;
                state.currentLoopCount++;
            }
        }
    }

    void AnimatorStateMachine::advancePreviousStateTime(float deltaTime)
    {
        const animator::AnimatorState* prevState = getPreviousAnimatorState();
        if (!prevState)
            return;

        state.previousStateTime += deltaTime * prevState->playbackSpeed;

        float prevDuration = getAnimationDuration(state.previousStateId);
        if (prevDuration > 0.0f && prevState->loop)
        {
            while (state.previousStateTime >= prevDuration)
            {
                state.previousStateTime -= prevDuration;
            }
        }
    }

    bool AnimatorStateMachine::stepPlayhead(float deltaTime)
    {
        // VK-1829: a paused machine reports no events, not the ones of the frame it last ran.
        firedEventsThisFrame.clear();
        if (!initialized || !activeGraph || !state.isPlaying)
            return false;

        advanceStateTime(deltaTime);

        if (state.isBlending)
            advancePreviousStateTime(deltaTime);

        updateBlending(deltaTime);

        if (!state.isBlending)
            evaluateTransitions();

        fireTriggeredEvents();
        return true;
    }

    void AnimatorStateMachine::update(float deltaTime)
    {
        if (stepPlayhead(deltaTime))
            evaluateCurrentPose();
    }

    void AnimatorStateMachine::advanceWithoutPose(float deltaTime)
    {
        // VK-1838: an instance-group follower copies its leader's palette, but its own playhead must keep moving:
        // before, a follower never ran update(), so its time, events and root motion froze while it followed.
        if (!stepPlayhead(deltaTime))
            return;

        // evaluateCurrentPose() returns before updateRootMotionDelta() when there is no skeleton (it clears the
        // palette and warns instead), so the root-motion state stays untouched here too. currentBoneMatrices is
        // left alone: a follower shows its leader's palette.
        if (rootMotionEnabled && skeletonData)
            updateRootMotionDelta(sampleCurrentRootPosition());
    }

    void AnimatorStateMachine::fireTriggeredEvents()
    {
        firedEventsThisFrame.clear();

        if (!activeGraph)
            return;

        const animator::AnimatorState* currentState = getCurrentAnimatorState();
        if (!currentState)
            return;

        float duration = getAnimationDuration(state.currentStateId);
        if (duration <= 0.0f)
            return;

        const float currentNormalized = std::fmod(state.stateTime / duration, 1.0f);
        const float prevNormalized = state.previousNormalizedTime;

        const bool looped = (state.currentLoopCount != eventLastLoopCount) || (currentNormalized < prevNormalized);

        // Shared crossing test: fires an event when the playhead crosses its normalizedTime this
        // frame, with loop-wrap handling identical for both event sources below.
        const auto shouldFire = [&](const animator::AnimationEvent& event) -> bool
        {
            if (looped)
            {
                return (event.normalizedTime > prevNormalized) ||
                       (event.normalizedTime <= currentNormalized);
            }
            return (event.normalizedTime > prevNormalized) &&
                   (event.normalizedTime <= currentNormalized);
        };

        // Source A: state-level events authored directly on the animator state.
        for (const auto& event : currentState->events)
        {
            if (shouldFire(event))
                firedEventsThisFrame.push_back(&event);
        }

        // Source B: timeline notify events authored on the .vfAnim clip itself (VK-1425). Only
        // single-clip states have a canonical clip; blend-tree states keep firing state events only.
        // Pointers reference the resource-cached AnimationData, stable for the state machine lifetime.
        if (!currentState->blendTree.has_value())
        {
            auto it = loadedAnimations.find(state.currentStateId);
            if (it != loadedAnimations.end() && it->second)
            {
                for (const auto& event : it->second->events)
                {
                    if (shouldFire(event))
                        firedEventsThisFrame.push_back(&event);
                }
            }
        }

        eventLastLoopCount = state.currentLoopCount;
    }

    bool AnimatorStateMachine::shouldEvaluateExitTime(const animator::AnimatorTransition& transition,
                                                        float normalizedTime, bool isLooping) const
    {
        const float exitTime = transition.exitTime;
        const float prevTime = state.previousNormalizedTime;

        if (!isLooping)
        {
            return normalizedTime >= exitTime;
        }

        bool alreadyEvaluatedThisLoop = (state.exitTimeEvaluatedAtLoop == state.currentLoopCount) &&
                                        (prevTime >= exitTime);
        if (alreadyEvaluatedThisLoop)
        {
            return false;
        }

        bool crossedThisFrame = (prevTime < exitTime) && (normalizedTime >= exitTime);
        if (crossedThisFrame)
        {
            return true;
        }

        if (normalizedTime >= exitTime)
        {
            return true;
        }

        bool loopOccurred = normalizedTime < prevTime;
        bool wasBeforeExitTime = prevTime < exitTime;
        if (loopOccurred && wasBeforeExitTime)
        {
            return true;
        }

        return false;
    }

    bool AnimatorStateMachine::checkTransitionConditions(const animator::AnimatorTransition& transition) const
    {
        if (transition.sourceStateId != 0 && transition.targetStateId == state.currentStateId)
        {
            return false;
        }

        if (transition.hasExitTime)
        {
            float duration = getAnimationDuration(state.currentStateId);
            if (duration > 0.0f)
            {
                float normalizedTime = std::fmod(state.stateTime / duration, 1.0f);
                const animator::AnimatorState* animState = getCurrentAnimatorState();
                bool isLooping = animState && animState->loop;

                if (!shouldEvaluateExitTime(transition, normalizedTime, isLooping))
                {
                    return false;
                }
            }
        }

        return animator::evaluateAllConditions(transition.conditions, *parameters);
    }

    void AnimatorStateMachine::executeTransition(const animator::AnimatorTransition& transition)
    {
        if (transition.hasExitTime)
        {
            state.exitTimeEvaluatedAtLoop = state.currentLoopCount;
        }

        startTransition(transition);

        for (const auto& condition : transition.conditions)
        {
            const auto* param = activeGraph->findParameter(condition.parameterName);
            if (param && param->type == animator::AnimatorParameterType::Trigger)
            {
                parameters->resetTrigger(condition.parameterName);
            }
        }
    }

    void AnimatorStateMachine::evaluateTransitions()
    {
        if (!activeGraph)
            return;

        auto transitions = activeGraph->getTransitionsFromState(state.currentStateId);

        for (const animator::AnimatorTransition* transition : transitions)
        {
            if (checkTransitionConditions(*transition))
            {
                executeTransition(*transition);
                break;
            }
            else if (transition->hasExitTime)
            {
                state.exitTimeEvaluatedAtLoop = state.currentLoopCount;
            }
        }
    }

    void AnimatorStateMachine::startTransition(const animator::AnimatorTransition& transition)
    {
        state.previousStateId = state.currentStateId;
        state.previousStateTime = state.stateTime;

        loadAnimationForState(state.previousStateId);

        state.currentStateId = transition.targetStateId;
        state.stateTime = 0.0f;

        state.currentLoopCount = 0;
        state.exitTimeEvaluatedAtLoop = 0;
        state.previousNormalizedTime = 0.0f;
        // Keep the event loop-tracking in step with the reset loop count, otherwise the first frame
        // of the new state sees currentLoopCount(0) != eventLastLoopCount(>0) and spuriously treats
        // it as a wrap, firing every event with normalizedTime > 0 (VK-1425).
        eventLastLoopCount = 0;

        loadAnimationForState(state.currentStateId);

        state.blendDuration = transition.blendDuration;
        state.blendElapsed = 0.0f;
        state.blendWeight = 0.0f;
        state.isBlending = transition.blendDuration > 0.0f;
    }

    void AnimatorStateMachine::updateBlending(float deltaTime)
    {
        if (!state.isBlending)
        {
            return;
        }

        state.blendElapsed += deltaTime;

        if (state.blendDuration > 0.0f)
        {
            state.blendWeight = std::min(state.blendElapsed / state.blendDuration, 1.0f);
        }
        else
        {
            state.blendWeight = 1.0f;
        }

        if (state.blendWeight >= 1.0f)
        {
            state.isBlending = false;
            state.blendWeight = 0.0f;
            state.blendDuration = 0.0f;
            state.blendElapsed = 0.0f;
        }
    }

    std::vector<glm::mat4> AnimatorStateMachine::evaluateStatePose(
        uint32_t stateId, float time, StateEvaluators& evaluators, glm::vec3* outRootPos) const
    {
        const animator::AnimatorState* animState = activeGraph->findStateById(stateId);

        if (animState && hasBlendTree(stateId))
        {
            if (outRootPos)
                return evaluateBlendTreePose(*animState, time, evaluators.tree, *outRootPos);
            return evaluateBlendTreePose(*animState, time, evaluators.tree);
        }

        auto it = loadedAnimations.find(stateId);
        if (it == loadedAnimations.end() || !it->second)
            return {};

        evaluators.tree.clear();
        AnimationEvaluator& evaluator = evaluators.clip;
        evaluator.ensureLoaded(*it->second, *skeletonData, retargetContext);
        float timeInTicks = evaluator.secondsToTicks(time);

        if (outRootPos)
            return evaluator.evaluatePose(timeInTicks, *outRootPos);
        return evaluator.evaluatePose(timeInTicks);
    }

    bool AnimatorStateMachine::evaluateStateLocalPose(
        uint32_t stateId, float time, StateEvaluators& evaluators, glm::vec3* outRootPos) const
    {
        if (!activeGraph || !skeletonData || hasBlendTree(stateId))
            return false;

        auto it = loadedAnimations.find(stateId);
        if (it == loadedAnimations.end() || !it->second)
            return false;

        evaluators.tree.clear();
        AnimationEvaluator& evaluator = evaluators.clip;
        evaluator.ensureLoaded(*it->second, *skeletonData, retargetContext);
        float timeInTicks = evaluator.secondsToTicks(time);

        if (outRootPos)
            evaluator.evaluateLocalPose(timeInTicks, *outRootPos);
        else
            evaluator.evaluateLocalPose(timeInTicks);

        return !evaluator.getEvaluatedBones().empty();
    }

    void AnimatorStateMachine::updateRootMotionDelta(const glm::vec3& currentRootPosition)
    {
        if (rootMotionFirstFrame)
        {
            rootMotionDelta = glm::vec3(0.0f);
            rootMotionFirstFrame = false;
        }
        else if (state.currentLoopCount != rootMotionLastLoopCount)
        {
            rootMotionDelta = glm::vec3(0.0f);
        }
        else
        {
            rootMotionDelta = currentRootPosition - previousRootPosition;
        }

        previousRootPosition = currentRootPosition;
        rootMotionLastLoopCount = state.currentLoopCount;
    }

    void AnimatorStateMachine::evaluateBlendingPose(glm::vec3& outRootPosition)
    {
        glm::vec3 prevRoot{0.0f}, currRoot{0.0f};
        glm::vec3* prevRootPtr = rootMotionEnabled ? &prevRoot : nullptr;
        glm::vec3* currRootPtr = rootMotionEnabled ? &currRoot : nullptr;

        // Whether each endpoint is a blend-tree state determines if a single evaluator retains its
        // local pose (plain states do; blend trees route through an internal evaluator and do not).
        const bool prevIsTree = hasBlendTree(state.previousStateId);
        const bool currIsTree = hasBlendTree(state.currentStateId);

        if (!prevIsTree && !currIsTree && skeletonData)
        {
            const bool prevOk = evaluateStateLocalPose(state.previousStateId, state.previousStateTime,
                                                       previousEvaluators, prevRootPtr);
            const bool currOk = evaluateStateLocalPose(state.currentStateId, state.stateTime,
                                                       currentEvaluators, currRootPtr);

            if (prevOk && currOk)
            {
                currentBoneMatrices = AnimationBlender::blendLocalPoses(
                    previousEvaluators.clip.getEvaluatedBones(),
                    currentEvaluators.clip.getEvaluatedBones(),
                    state.blendWeight, *skeletonData);
                if (rootMotionEnabled)
                    outRootPosition = glm::mix(prevRoot, currRoot, state.blendWeight);
            }
            else if (currOk)
            {
                std::vector<glm::mat4> locals;
                const auto& bones = currentEvaluators.clip.getEvaluatedBones();
                locals.reserve(bones.size());
                for (const auto& bone : bones)
                    locals.push_back(bone.localTransform);
                currentBoneMatrices = composeSkinningPalette(locals, *skeletonData);
                if (rootMotionEnabled)
                    outRootPosition = currRoot;
            }
            return;
        }

        auto prevPose = evaluateStatePose(state.previousStateId, state.previousStateTime,
                                           previousEvaluators, prevRootPtr);
        auto currPose = evaluateStatePose(state.currentStateId, state.stateTime,
                                           currentEvaluators, currRootPtr);

        if (!prevPose.empty() && !currPose.empty())
        {
            // Blend-tree endpoints still have no single source evaluator, so keep their legacy
            // palette blend fallback.
            currentBoneMatrices = AnimationBlender::blendPoses(prevPose, currPose, state.blendWeight);
            if (rootMotionEnabled)
                outRootPosition = glm::mix(prevRoot, currRoot, state.blendWeight);
        }
        else if (!currPose.empty())
        {
            currentBoneMatrices = currPose;
            if (rootMotionEnabled)
                outRootPosition = currRoot;
        }
    }

    void AnimatorStateMachine::evaluateCurrentPose()
    {
        if (!activeGraph || !skeletonData)
        {
            vfLogWarning("[AnimatorStateMachine] Cannot evaluate pose: activeGraph={}, skeletonData={}",
                         activeGraph != nullptr, skeletonData != nullptr);
            currentBoneMatrices.clear();
            return;
        }

        glm::vec3 currentRootPosition{0.0f};

        if (state.isBlending)
        {
            evaluateBlendingPose(currentRootPosition);
        }
        else
        {
            previousEvaluators.tree.clear(); // no blend: only the current state's tree clips stay in memory
            glm::vec3* rootPtr = rootMotionEnabled ? &currentRootPosition : nullptr;
            auto pose = evaluateStatePose(state.currentStateId, state.stateTime,
                                           currentEvaluators, rootPtr);
            if (!pose.empty())
            {
                currentBoneMatrices = std::move(pose);
            }
            else
            {
                vfLogWarning("[AnimatorStateMachine] Animation not found for state {}",
                             state.currentStateId);
            }
        }

        if (rootMotionEnabled)
            updateRootMotionDelta(currentRootPosition);
    }

    bool AnimatorStateMachine::sampleStateRootPosition(uint32_t stateId, float time, StateEvaluators& evaluators,
                                                       glm::vec3& outRootPosition) const
    {
        // VK-1838: the root half of evaluateStatePose() / evaluateStateLocalPose(). True exactly when they would
        // produce a pose for the state, with outRootPosition the root position they report. On false
        // outRootPosition is zero or untouched; the callers start from zero, as evaluateCurrentPose() does.
        const animator::AnimatorState* animState = activeGraph->findStateById(stateId);
        if (animState && hasBlendTree(stateId))
        {
            // evaluateBlendTreePose()'s guards (hasBlendTree() already implies blendTree.has_value()).
            if (!skeletonData || !animationLoadCallback)
                return false;
            return blendTreeEvaluator.sampleRootPosition(animState->blendTree.value(), *parameters, *skeletonData,
                                                         time, animationLoadCallback, outRootPosition, retargetContext,
                                                         &evaluators.tree);
        }

        auto it = loadedAnimations.find(stateId);
        if (it == loadedAnimations.end() || !it->second)
            return false;

        evaluators.tree.clear();
        AnimationEvaluator& evaluator = evaluators.clip;
        evaluator.ensureLoaded(*it->second, *skeletonData, retargetContext);

        if (!evaluator.sampleRootPosition(evaluator.secondsToTicks(time), outRootPosition))
        {
            outRootPosition = glm::vec3(0.0f); // what evaluatePose() / evaluateLocalPose() report on failure
            return false;
        }
        return true;
    }

    glm::vec3 AnimatorStateMachine::sampleCurrentRootPosition()
    {
        // VK-1838: mirrors evaluateCurrentPose(). Both cross-fade branches of evaluateBlendingPose() (two plain
        // clips, or a blend-tree end) mix the two roots when both ends produce a pose, take the current end's
        // root when only it does, and leave zero otherwise; each end uses the evaluator the full path uses.
        glm::vec3 currentRootPosition{0.0f};

        if (!state.isBlending)
        {
            previousEvaluators.tree.clear();
            // Failure leaves zero, as the full path does (it only adds a warning about the missing pose).
            static_cast<void>(sampleStateRootPosition(state.currentStateId, state.stateTime, currentEvaluators,
                                                      currentRootPosition));
            return currentRootPosition;
        }

        glm::vec3 prevRoot{0.0f}, currRoot{0.0f};
        const bool prevOk = sampleStateRootPosition(state.previousStateId, state.previousStateTime,
                                                    previousEvaluators, prevRoot);
        const bool currOk = sampleStateRootPosition(state.currentStateId, state.stateTime,
                                                    currentEvaluators, currRoot);

        if (prevOk && currOk)
            currentRootPosition = glm::mix(prevRoot, currRoot, state.blendWeight);
        else if (currOk)
            currentRootPosition = currRoot;

        return currentRootPosition;
    }
}
