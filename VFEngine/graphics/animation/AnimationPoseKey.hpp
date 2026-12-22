#pragma once

#include "resource/Types.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace animator
{
    struct AnimatorData;
}

namespace animation
{
    // Steps per clip cycle and per unit of blend-tree weight. Two animators whose inputs fall into the same steps may
    // share one palette, so these bound how far a follower's pose may be from its own.
    inline constexpr float POSE_PHASE_STEPS = 20.0f;
    inline constexpr float POSE_WEIGHT_STEPS = 32.0f;

    // Everything an animator's composed pose depends on (VK-1853). Instance groups share a palette only between equal
    // keys; the key is compared whole, so a hash collision never groups two poses. AnimationLayerStack::makePoseKey()
    // builds it. The LOD is not part of it: it decides when a pose is evaluated, never what it looks like.
    struct AnimationPoseKey
    {
        static constexpr std::size_t MAX_WORDS = 24;

        const animator::AnimatorData* animatorData = nullptr;
        const resource::SkeletonData* skeleton = nullptr;
        // VK-1838: the evaluator pins the root bone in place only while root motion is sampled, so palettes with root
        // motion on and off differ.
        bool rootMotion = false;
        std::uint8_t wordCount = 0;
        std::array<std::uint32_t, MAX_WORDS> words{};

        // False when the key is full: the pose has too many inputs to share.
        [[nodiscard]] bool push(std::uint32_t word)
        {
            if (wordCount >= MAX_WORDS)
                return false;
            words[wordCount++] = word;
            return true;
        }

        bool operator==(const AnimationPoseKey&) const = default;

        struct Hash
        {
            std::size_t operator()(const AnimationPoseKey& key) const noexcept
            {
                std::uint64_t hash = std::hash<const void*>{}(key.animatorData);
                const auto mix = [&hash](std::uint64_t value) { hash = (hash ^ (hash >> 32)) * 0x9E3779B97F4A7C15ULL + value; };
                mix(std::hash<const void*>{}(key.skeleton));
                mix(key.rootMotion ? 1u : 0u);
                for (std::size_t i = 0; i < key.wordCount; ++i)
                    mix(key.words[i]);
                return static_cast<std::size_t>(hash ^ (hash >> 32));
            }
        };
    };

    // The step of the clip's own cycle that `seconds` falls into. The evaluator wraps a time into the clip the same way,
    // so clips of different lengths in one blend tree each get their own phase.
    [[nodiscard]] inline std::uint32_t posePhaseBucket(const resource::AnimationData& clip, float seconds)
    {
        if (!(clip.duration > 0.0f))
            return 0;
        const float ticksPerSecond = clip.ticksPerSecond > 0.0f ? clip.ticksPerSecond : 24.0f;
        float phase = std::fmod(seconds * ticksPerSecond, clip.duration) / clip.duration;
        if (phase < 0.0f)
            phase += 1.0f;
        const float step = std::clamp(phase * POSE_PHASE_STEPS, 0.0f, POSE_PHASE_STEPS - 1.0f);
        return static_cast<std::uint32_t>(step);
    }
}
