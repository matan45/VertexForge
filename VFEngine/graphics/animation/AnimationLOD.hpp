#pragma once

#include "AnimationExport.hpp"
#include <glm/glm.hpp>
#include <cstdint>
#include <vector>

namespace animation
{
    enum class AnimationLODLevel : uint8_t
    {
        LOD0 = 0,  // 0-25m: posed every frame
        LOD1 = 1,  // 25-75m: posed every 2nd frame, cached poses interpolated between
        LOD2 = 2,  // 75-150m: posed every 6th frame, held between
        LOD3 = 3,  // 150m+: posed once when it comes into view, then frozen
        Count = 4
    };

    // What an animator does this frame (VK-1850). The LOD and the camera only decide about the pose: the playhead,
    // events, transitions and root motion advance on every frame, whichever step it is.
    enum class AnimationLODStep : uint8_t
    {
        AdvanceOnly, // keep showing the last palette
        Interpolate, // LOD1 between two evaluations: show a mix of the two cached poses
        Evaluate     // evaluate the pose
    };

    struct VF_ANIMATION_API AnimationLODConfig
    {
        float distanceThresholds[3] = {25.0f, 75.0f, 150.0f}; // beyond the last one: LOD3
        uint32_t updateIntervals[4] = {1, 2, 6, 0};  // frames between pose evaluations, 0 = frozen
    };

    #pragma warning(push)
    #pragma warning(disable: 4251)
    struct VF_ANIMATION_API EntityAnimationLODState
    {
        AnimationLODLevel currentLOD = AnimationLODLevel::LOD0;
        uint32_t framesSinceLastEval = 0;
        float distanceSquared = 0.0f;
        // Evaluate on the next visible frame whatever the interval: the palette is missing, was held while the
        // animator was off screen, or belongs to a coarser level (VK-1850).
        bool needsPose = true;

        std::vector<glm::mat4> cachedPoseA;
        std::vector<glm::mat4> cachedPoseB;
        bool hasCachedPoseA = false;
        bool hasCachedPoseB = false;

        // The next interpolation must not start from a pose of before a cull or a level change.
        void clearPoseCache()
        {
            hasCachedPoseA = false;
            hasCachedPoseB = false;
        }
    };
    #pragma warning(pop)

    class VF_ANIMATION_API AnimationLODManager
    {
    public:
        AnimationLODManager() = default;

        void setConfig(const AnimationLODConfig& cfg) { config = cfg; }
        const AnimationLODConfig& getConfig() const { return config; }
        AnimationLODConfig& getMutableConfig() { return config; }

        AnimationLODLevel computeLODLevel(float distanceSquared) const;

        // One frame of the animator's LOD state, and what to do with its pose (VK-1850). `visible`: inside the main
        // camera's frustum. `pinToLOD0`: pose it every visible frame whatever the distance.
        AnimationLODStep planStep(EntityAnimationLODState& state, float distanceSquared,
                                  bool visible, bool pinToLOD0) const;

        void interpolateCachedPoses(const EntityAnimationLODState& state,
                                     float t,
                                     std::vector<glm::mat4>& outMatrices) const;

        // Caches the pose an LOD1 animator evaluated this frame and replaces it with the one to show: the previous
        // evaluation's when the level interpolates (VK-1850). The frames up to the next evaluation then move from
        // that one to this one; showing the new pose first made every following frame step back in time.
        void cacheEvaluatedPose(EntityAnimationLODState& state, std::vector<glm::mat4>& pose) const;

        uint32_t getLODCount(AnimationLODLevel level) const { return lodCounts[static_cast<uint8_t>(level)]; }
        void resetLODCounts() { for (auto& c : lodCounts) c = 0; }
        void incrementLODCount(AnimationLODLevel level) { ++lodCounts[static_cast<uint8_t>(level)]; }
        // Add a batch of counts at once (used to merge per-thread histograms after a parallel gather).
        void addLODCount(AnimationLODLevel level, uint32_t n) { lodCounts[static_cast<uint8_t>(level)] += n; }

    private:
        AnimationLODConfig config;
        uint32_t lodCounts[4] = {0, 0, 0, 0};
    };
}
