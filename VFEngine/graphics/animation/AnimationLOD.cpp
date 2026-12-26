#include "AnimationLOD.hpp"
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <algorithm>
#include <utility>

namespace animation
{
    AnimationLODLevel AnimationLODManager::computeLODLevel(float distanceSquared) const
    {
        float dist2_0 = config.distanceThresholds[0] * config.distanceThresholds[0];
        float dist2_1 = config.distanceThresholds[1] * config.distanceThresholds[1];
        float dist2_2 = config.distanceThresholds[2] * config.distanceThresholds[2];

        if (distanceSquared < dist2_0)
            return AnimationLODLevel::LOD0;
        if (distanceSquared < dist2_1)
            return AnimationLODLevel::LOD1;
        if (distanceSquared < dist2_2)
            return AnimationLODLevel::LOD2;
        return AnimationLODLevel::LOD3;
    }

    AnimationLODStep AnimationLODManager::planStep(EntityAnimationLODState& state, float distanceSquared,
                                                   bool visible, bool pinToLOD0) const
    {
        if (!visible)
        {
            state.clearPoseCache();
            state.needsPose = true;
            return AnimationLODStep::AdvanceOnly;
        }

        const AnimationLODLevel previousLOD = state.currentLOD;
        state.distanceSquared = distanceSquared;
        state.currentLOD = pinToLOD0 ? AnimationLODLevel::LOD0 : computeLODLevel(distanceSquared);
        ++state.framesSinceLastEval;

        if (state.currentLOD != previousLOD)
        {
            state.clearPoseCache();
            if (state.currentLOD < previousLOD)
                state.needsPose = true;
        }

        const uint32_t interval = config.updateIntervals[static_cast<uint8_t>(state.currentLOD)];
        if (state.needsPose || (interval > 0 && state.framesSinceLastEval >= interval))
        {
            state.needsPose = false;
            state.framesSinceLastEval = 0;
            return AnimationLODStep::Evaluate;
        }

        if (state.currentLOD == AnimationLODLevel::LOD1 && interval > 0 &&
            state.hasCachedPoseA && state.hasCachedPoseB)
            return AnimationLODStep::Interpolate;

        return AnimationLODStep::AdvanceOnly;
    }

    void AnimationLODManager::interpolateCachedPoses(const EntityAnimationLODState& state,
                                                      float t,
                                                      std::vector<glm::mat4>& outMatrices) const
    {
        if (!state.hasCachedPoseA || !state.hasCachedPoseB)
            return;

        const auto& poseA = state.cachedPoseA;
        const auto& poseB = state.cachedPoseB;
        size_t minCount = std::min(poseA.size(), poseB.size());
        size_t maxCount = std::max(poseA.size(), poseB.size());
        outMatrices.resize(maxCount, glm::mat4(1.0f));

        t = std::clamp(t, 0.0f, 1.0f);

        for (size_t i = 0; i < minCount; ++i)
        {
            glm::vec3 scaleA, transA, skewA;
            glm::vec4 perspA;
            glm::quat rotA;
            glm::decompose(poseA[i], scaleA, rotA, transA, skewA, perspA);

            glm::vec3 scaleB, transB, skewB;
            glm::vec4 perspB;
            glm::quat rotB;
            glm::decompose(poseB[i], scaleB, rotB, transB, skewB, perspB);

            glm::vec3 interpTrans = glm::mix(transA, transB, t);
            glm::quat interpRot = glm::slerp(rotA, rotB, t);
            glm::vec3 interpScale = glm::mix(scaleA, scaleB, t);

            glm::mat4 T = glm::translate(glm::mat4(1.0f), interpTrans);
            glm::mat4 R = glm::mat4_cast(interpRot);
            glm::mat4 S = glm::scale(glm::mat4(1.0f), interpScale);
            outMatrices[i] = T * R * S;
        }
    }

    void AnimationLODManager::cacheEvaluatedPose(EntityAnimationLODState& state, std::vector<glm::mat4>& pose) const
    {
        std::swap(state.cachedPoseA, state.cachedPoseB);
        state.hasCachedPoseA = state.hasCachedPoseB;

        state.cachedPoseB = pose;
        state.hasCachedPoseB = true;

        const uint32_t interval = config.updateIntervals[static_cast<uint8_t>(state.currentLOD)];
        if (interval > 1 && state.hasCachedPoseA)
            pose = state.cachedPoseA;
    }
}
