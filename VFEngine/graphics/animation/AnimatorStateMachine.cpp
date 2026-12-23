#include "print/Log.hpp"
#include "AnimatorStateMachine.hpp"
#include "PlayheadMath.hpp"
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

    AnimatorStateMachine::PlayheadStep AnimatorStateMachine::advancePlayhead(uint32_t stateId, float time, float deltaTime) const
    {
        PlayheadStep step{stateId, time, time, 0};
        const animator::AnimatorState* animState = activeGraph->findStateById(stateId);
        if (!animState)
            return step;

        float advance = deltaTime * animState->playbackSpeed;
        if (animState->blendTree.has_value())
        {
            // VK-1875: a tree's clock counts cycles, at the rate of the clips that contribute now. All its clips share
            // the phase, so walk and run stay in step and none is cut at another's length.
            const float seconds = getStateDurationSeconds(stateId);
            advance = seconds > 0.0f ? advance / seconds : 0.0f;
        }

        step.to += advance;
        step.wraps = foldPlayhead(step.to, statePeriod(stateId), animState->loop);
        return step;
    }

    void AnimatorStateMachine::advanceStateTime(float deltaTime)
    {
        currentStep = advancePlayhead(state.currentStateId, state.stateTime, deltaTime);
        state.previousNormalizedTime = normalizedPlayhead(currentStep.from, statePeriod(state.currentStateId));
        state.stateTime = currentStep.to;
        state.currentLoopCount += currentStep.wraps;
    }

    void AnimatorStateMachine::advancePreviousStateTime(float deltaTime)
    {
        previousStep = advancePlayhead(state.previousStateId, state.previousStateTime, deltaTime);
        state.previousStateTime = previousStep.to;
    }

    bool AnimatorStateMachine::stepPlayhead(float deltaTime)
    {
        // VK-1829: a paused machine reports no events, not the ones of the frame it last ran.
        firedEventsThisFrame.clear();
        firedEventsState = nullptr;
        if (!initialized || !activeGraph || !state.isPlaying)
            return false;

        leftInstantly = false;
        previousStep = PlayheadStep{};
        advanceStateTime(deltaTime);

        if (state.isBlending)
            advancePreviousStateTime(deltaTime);

        updateBlending(deltaTime);

        // VK-1872: before the transitions, which replace the current state: the events it crossed this frame are its own.
        fireTriggeredEvents();

        if (!state.isBlending)
            evaluateTransitions();

        return true;
    }

    void AnimatorStateMachine::update(float deltaTime)
    {
        if (!stepPlayhead(deltaTime))
            return;

        evaluateCurrentPose();
        if (rootMotionEnabled && skeletonData)
            rootMotionDelta = computeRootMotionDelta();
    }

    void AnimatorStateMachine::advanceWithoutPose(float deltaTime)
    {
        // VK-1838: an instance-group follower copies its leader's palette, but its own playhead must keep moving:
        // before, a follower never ran update(), so its time, events and root motion froze while it followed.
        if (!stepPlayhead(deltaTime))
            return;

        // currentBoneMatrices is left alone: a follower shows its leader's palette. Without a skeleton the root motion
        // stays untouched, as in update().
        if (rootMotionEnabled && skeletonData)
            rootMotionDelta = computeRootMotionDelta();
    }

    void AnimatorStateMachine::evaluatePoseNow()
    {
        if (initialized && activeGraph && skeletonData)
            evaluateCurrentPose();
    }

    void AnimatorStateMachine::fireTriggeredEvents()
    {
        if (!activeGraph)
            return;

        const animator::AnimatorState* currentState = getCurrentAnimatorState();
        if (!currentState)
            return;

        const float period = statePeriod(state.currentStateId);
        if (period <= 0.0f)
            return;

        firedEventsState = currentState;

        const float currentNormalized = normalizedPlayhead(currentStep.to, period);
        const float prevNormalized = state.previousNormalizedTime;

        const bool looped = currentStep.wraps > 0 || currentNormalized < prevNormalized;
        // An event at 0.0 fires when the state starts to play. A one-shot has no wrap to fire it (VK-1879).
        const bool entering = currentStep.from == 0.0f && state.currentLoopCount == 0 && currentNormalized > prevNormalized;

        // Shared crossing test: fires an event when the playhead crosses its normalizedTime this
        // frame, with loop-wrap handling identical for both event sources below.
        const auto shouldFire = [&](const animator::AnimationEvent& event) -> bool
        {
            if (looped)
            {
                return currentStep.wraps > 1 ||
                       (event.normalizedTime > prevNormalized) ||
                       (event.normalizedTime <= currentNormalized);
            }
            const bool afterStart = event.normalizedTime > prevNormalized ||
                                    (entering && event.normalizedTime == prevNormalized);
            return afterStart && event.normalizedTime <= currentNormalized;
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

        bool loopOccurred = currentStep.wraps > 0 || normalizedTime < prevTime;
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
            // A state without a length (no clip loads) never reaches an exit time, so it does not wait for one.
            if (getStateDurationSeconds(state.currentStateId) > 0.0f)
            {
                const float normalizedTime = normalizedPlayhead(state.stateTime, statePeriod(state.currentStateId));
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

        // VK-1869: this frame's motion was the source's; the target has not moved yet.
        previousStep = currentStep;
        currentStep = PlayheadStep{state.currentStateId, 0.0f, 0.0f, 0};
        leftInstantly = transition.blendDuration <= 0.0f;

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

    void AnimatorStateMachine::evaluateBlendingPose()
    {
        // With root motion on, asking for the root position makes the evaluator pin the root bone in place. The motion
        // itself comes from computeRootMotionDelta() (VK-1869).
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
            }
            else if (currOk)
            {
                std::vector<glm::mat4> locals;
                const auto& bones = currentEvaluators.clip.getEvaluatedBones();
                locals.reserve(bones.size());
                for (const auto& bone : bones)
                    locals.push_back(bone.localTransform);
                currentBoneMatrices = composeSkinningPalette(locals, *skeletonData);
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
        }
        else if (!currPose.empty())
        {
            currentBoneMatrices = currPose;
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

        if (state.isBlending)
        {
            evaluateBlendingPose();
        }
        else
        {
            previousEvaluators.tree.clear(); // no blend: only the current state's tree clips stay in memory
            glm::vec3 rootPosition{0.0f};
            glm::vec3* rootPtr = rootMotionEnabled ? &rootPosition : nullptr; // pins the root bone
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
    }

    bool AnimatorStateMachine::sampleStateRootPosition(uint32_t stateId, float time, StateEvaluators& evaluators,
                                                       glm::vec3& outRootPosition) const
    {
        // VK-1838: the root half of evaluateStatePose() / evaluateStateLocalPose(). True exactly when they would
        // produce a pose for the state, with outRootPosition the root position they report. On false
        // outRootPosition is zero or untouched. For a blend tree `time` is the phase, as in the pose.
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

    bool AnimatorStateMachine::stepRootDelta(const PlayheadStep& step, StateEvaluators& evaluators, glm::vec3& outDelta) const
    {
        outDelta = glm::vec3(0.0f);

        glm::vec3 from{0.0f}, to{0.0f};
        if (!sampleStateRootPosition(step.stateId, step.from, evaluators, from) ||
            !sampleStateRootPosition(step.stateId, step.to, evaluators, to))
            return false;
        outDelta = to - from;

        // Each wrap played on to the end of the cycle and went back to its start.
        if (step.wraps > 0)
        {
            glm::vec3 start{0.0f}, end{0.0f};
            if (sampleStateRootPosition(step.stateId, 0.0f, evaluators, start) &&
                sampleStateRootPosition(step.stateId, statePeriod(step.stateId), evaluators, end))
                outDelta += static_cast<float>(step.wraps) * (end - start);
        }
        return true;
    }

    glm::vec3 AnimatorStateMachine::computeRootMotionDelta()
    {
        glm::vec3 delta{0.0f};

        if (state.isBlending)
        {
            // Blend the motions, not the root positions: the two clips' roots may be far apart, and the changing
            // weight would carry the entity from one to the other.
            glm::vec3 previousDelta{0.0f};
            const bool previousOk = stepRootDelta(previousStep, previousEvaluators, previousDelta);
            if (!stepRootDelta(currentStep, currentEvaluators, delta))
                return glm::vec3(0.0f);
            return previousOk ? glm::mix(previousDelta, delta, state.blendWeight) : delta;
        }

        if (leftInstantly)
        {
            static_cast<void>(stepRootDelta(previousStep, previousEvaluators, delta));
            return delta;
        }

        previousEvaluators.tree.clear(); // as evaluateCurrentPose() does
        static_cast<void>(stepRootDelta(currentStep, currentEvaluators, delta));
        return delta;
    }
}
