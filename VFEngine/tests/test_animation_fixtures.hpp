#pragma once

#include <doctest.h>

#include <animation/AnimatorStateMachine.hpp>
#include <animation/BlendTree.hpp>
#include <animator/AnimatorTypes.hpp>
#include <animator/AnimationEventTypes.hpp>
#include <animator/BlendTreeTypes.hpp>
#include <asset/AssetRef.hpp>
#include <asset/AssetGUID.hpp>
#include <resource/Types.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// Skeletons, clips, graphs and comparisons shared by the animator tests: test_animation_follower_advance.cpp
// (VK-1838, where they come from), test_animation_evaluator_reuse.cpp (VK-1852) and test_animation_lod_advance.cpp
// (VK-1850). Include it last.
namespace animation_fixtures
{
    namespace fs = std::filesystem;

    inline constexpr float kRootTolerance = 1e-6f;
    inline constexpr float kFrame = 1.0f / 60.0f;

    inline std::string describe(const glm::vec3& v)
    {
        std::ostringstream out;
        out << "(" << v.x << ", " << v.y << ", " << v.z << ")";
        return out.str();
    }

    inline bool closeTo(const glm::vec3& a, const glm::vec3& b, float tolerance = kRootTolerance)
    {
        return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance && std::abs(a.z - b.z) <= tolerance;
    }

    inline asset::AssetRef clipRef(uint64_t guid, const std::string& path)
    {
        // A cached path: resolve() returns it without the AssetDatabase, and the loaders below key on it.
        return asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::fromValue(guid), path);
    }

    // One-bone skeleton with bind and inverse bind poses (AnimationEvaluator::loadAnimation needs both).
    inline resource::SkeletonData makeSkeleton()
    {
        resource::SkeletonData s;
        s.bones.resize(1);
        s.bindPoses.resize(1);
        s.inverseBindPoses.resize(1);

        s.bones[0].name = "Root";
        s.bones[0].parentIndex = -1;
        s.bones[0].offsetMatrix = glm::mat4(1.0f);
        s.bones[0].preTransform = glm::mat4(1.0f);
        s.bindPoses[0] = glm::mat4(1.0f);
        s.inverseBindPoses[0] = glm::mat4(1.0f);
        s.globalInverseTransform = glm::mat4(1.0f);
        return s;
    }

    // test_animation_snapshot_bridge.cpp's makeMovingClip, with the name, end position and length as parameters: the
    // root moves linearly from the origin to `end` over `ticks` ticks at `ticksPerSecond`.
    inline resource::AnimationData makeMovingClip(const std::string& name = "walk", const glm::vec3& end = glm::vec3(2.0f, 0.0f, 0.0f),
                                           float ticks = 24.0f, float ticksPerSecond = 24.0f)
    {
        resource::AnimationData clip;
        clip.name = name;
        clip.duration = ticks;
        clip.ticksPerSecond = ticksPerSecond;

        resource::BoneAnimation root;
        root.boneName = "Root";
        root.positionKeys = {{0.0f, glm::vec3(0.0f)}, {ticks, end}};
        clip.channels.push_back(root);
        return clip;
    }

    // Three bones: a static "Armature" (one position key, an animated rotation), "Hips" one unit above it with four
    // unevenly spaced position keys, and "Hand" below the hips, also moving. The root-motion bone is "Hips": the
    // shallowest bone with more than one position key.
    inline resource::SkeletonData makeRigSkeleton()
    {
        resource::SkeletonData s;
        s.bones.resize(3);
        s.bindPoses.resize(3, glm::mat4(1.0f));
        s.inverseBindPoses.resize(3, glm::mat4(1.0f));

        s.bones[0].name = "Armature";
        s.bones[0].parentIndex = -1;
        s.bones[1].name = "Hips";
        s.bones[1].parentIndex = 0;
        s.bones[1].offsetMatrix = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        s.bones[2].name = "Hand";
        s.bones[2].parentIndex = 1;
        s.bones[2].offsetMatrix = glm::translate(glm::mat4(1.0f), glm::vec3(0.3f, 0.0f, 0.0f));
        s.globalInverseTransform = glm::mat4(1.0f);
        return s;
    }

    // 30 ticks at 30 ticks/s (1 s).
    inline resource::AnimationData makeRigClip()
    {
        resource::AnimationData clip;
        clip.name = "rig";
        clip.duration = 30.0f;
        clip.ticksPerSecond = 30.0f;

        resource::BoneAnimation armature;
        armature.boneName = "Armature";
        armature.positionKeys = {{0.0f, glm::vec3(0.0f)}};
        armature.rotationKeys = {{0.0f, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)},
                                 {30.0f, glm::angleAxis(0.5f, glm::vec3(0.0f, 1.0f, 0.0f))}};
        clip.channels.push_back(armature);

        resource::BoneAnimation hips;
        hips.boneName = "Hips";
        hips.positionKeys = {{0.0f, glm::vec3(0.0f, 1.0f, 0.0f)},
                             {7.0f, glm::vec3(0.4f, 1.1f, 0.2f)},
                             {19.0f, glm::vec3(1.3f, 0.95f, 0.6f)},
                             {30.0f, glm::vec3(2.0f, 1.0f, 1.0f)}};
        clip.channels.push_back(hips);

        resource::BoneAnimation hand;
        hand.boneName = "Hand";
        hand.positionKeys = {{0.0f, glm::vec3(0.3f, 0.0f, 0.0f)}, {30.0f, glm::vec3(0.3f, 0.5f, 0.0f)}};
        clip.channels.push_back(hand);
        return clip;
    }

    // Times past the clip's end (the evaluator wraps them), in ticks.
    inline std::vector<float> tickSweep(float duration)
    {
        std::vector<float> times;
        for (float t = 0.0f; t < duration * 2.5f; t += 0.73f)
            times.push_back(t);
        times.push_back(duration);
        times.push_back(duration * 2.0f);
        return times;
    }

    // Clips looked up by the path their reference caches (clipRef). Not copyable: loaders point at it.
    struct ClipLibrary
    {
        resource::AnimationData idle = makeMovingClip("idle", glm::vec3(0.0f, 0.0f, 0.1f), 36.0f, 24.0f);
        resource::AnimationData walk = makeMovingClip("walk", glm::vec3(2.0f, 0.0f, 0.0f), 24.0f, 24.0f);
        resource::AnimationData run;
        resource::AnimationData strafe = makeMovingClip("strafe", glm::vec3(-1.5f, 0.0f, 0.0f), 36.0f, 30.0f);

        ClipLibrary()
        {
            // 0.8 s with a bob in the middle.
            run.name = "run";
            run.duration = 16.0f;
            run.ticksPerSecond = 20.0f;
            resource::BoneAnimation root;
            root.boneName = "Root";
            root.positionKeys = {{0.0f, glm::vec3(0.0f)}, {8.0f, glm::vec3(0.0f, 0.3f, 2.0f)}, {16.0f, glm::vec3(0.0f, 0.0f, 4.0f)}};
            run.channels.push_back(root);

            walk.events = {{"WalkClipMark", 0.6f, ""}};
        }
        ClipLibrary(const ClipLibrary&) = delete;
        ClipLibrary& operator=(const ClipLibrary&) = delete;

        const resource::AnimationData* find(const std::string& path) const
        {
            if (path == "idle") return &idle;
            if (path == "walk") return &walk;
            if (path == "run") return &run;
            if (path == "strafe") return &strafe;
            return nullptr;
        }

        animation::AnimationLoadCallback loader() const
        {
            return [this](const std::string& path) { return find(path); };
        }
    };

    inline animator::BlendTreeEntry treeEntry(uint64_t guid, const std::string& path, float threshold, const glm::vec2& position)
    {
        animator::BlendTreeEntry entry;
        entry.animationRef = clipRef(guid, path);
        entry.threshold = threshold;
        entry.position = position;
        return entry;
    }

    // The first field of the public machine state that differs, or "" when every field is equal.
    inline std::string machineStateDiff(const animation::AnimatorStateMachineState& a, const animation::AnimatorStateMachineState& b)
    {
        std::ostringstream out;
        if (a.currentStateId != b.currentStateId) out << "currentStateId " << a.currentStateId << " vs " << b.currentStateId;
        else if (a.previousStateId != b.previousStateId) out << "previousStateId " << a.previousStateId << " vs " << b.previousStateId;
        else if (a.stateTime != b.stateTime) out << "stateTime " << a.stateTime << " vs " << b.stateTime;
        else if (a.previousStateTime != b.previousStateTime) out << "previousStateTime " << a.previousStateTime << " vs " << b.previousStateTime;
        else if (a.blendWeight != b.blendWeight) out << "blendWeight " << a.blendWeight << " vs " << b.blendWeight;
        else if (a.blendDuration != b.blendDuration) out << "blendDuration " << a.blendDuration << " vs " << b.blendDuration;
        else if (a.blendElapsed != b.blendElapsed) out << "blendElapsed " << a.blendElapsed << " vs " << b.blendElapsed;
        else if (a.isBlending != b.isBlending) out << "isBlending " << a.isBlending << " vs " << b.isBlending;
        else if (a.isPlaying != b.isPlaying) out << "isPlaying " << a.isPlaying << " vs " << b.isPlaying;
        else if (a.currentLoopCount != b.currentLoopCount) out << "currentLoopCount " << a.currentLoopCount << " vs " << b.currentLoopCount;
        else if (a.exitTimeEvaluatedAtLoop != b.exitTimeEvaluatedAtLoop) out << "exitTimeEvaluatedAtLoop " << a.exitTimeEvaluatedAtLoop << " vs " << b.exitTimeEvaluatedAtLoop;
        else if (a.previousNormalizedTime != b.previousNormalizedTime) out << "previousNormalizedTime " << a.previousNormalizedTime << " vs " << b.previousNormalizedTime;
        return out.str();
    }

    inline std::vector<std::string> firedNames(const animation::AnimatorStateMachine& sm)
    {
        std::vector<std::string> out;
        for (const auto* e : sm.getFiredEvents())
            out.push_back(e->name);
        return out;
    }

    // Walk (1, a clip) and Run (2, a clip or a 1D blend tree of walk and run). Walk -> Run on exit time 0.5 once "go"
    // is set, blended over 0.25 s; Run -> Walk on the "back" trigger, blended over backBlend (0 = instant).
    inline animator::AnimatorGraph makeTwinGraph(bool runIsBlendTree, float backBlend)
    {
        animator::AnimatorGraph graph;
        graph.parameters.push_back({"go", animator::AnimatorParameterType::Bool, false});
        graph.parameters.push_back({"back", animator::AnimatorParameterType::Trigger, false});
        graph.parameters.push_back({"speed", animator::AnimatorParameterType::Float, 0.6f});

        animator::AnimatorState walk;
        walk.id = 1;
        walk.name = "Walk";
        walk.animationRef = clipRef(0xC1ull, "walk");
        walk.loop = true;
        walk.events = {{"WalkStep", 0.25f, ""}, {"WalkPlant", 0.75f, ""}};
        graph.states.push_back(walk);

        animator::AnimatorState run;
        run.id = 2;
        run.name = "Run";
        run.loop = true;
        run.events = {{"RunStep", 0.5f, ""}};
        if (runIsBlendTree)
        {
            animator::BlendTreeData tree;
            tree.type = animator::BlendTreeType::BlendTree1D;
            tree.parameterName = "speed";
            tree.entries.push_back(treeEntry(0xC2ull, "walk", 0.0f, glm::vec2(0.0f)));
            tree.entries.push_back(treeEntry(0xC3ull, "run", 1.0f, glm::vec2(0.0f)));
            run.blendTree = tree;
        }
        else
        {
            run.animationRef = clipRef(0xC3ull, "run");
        }
        graph.states.push_back(run);

        animator::AnimatorTransition toRun;
        toRun.id = 1;
        toRun.sourceStateId = 1;
        toRun.targetStateId = 2;
        toRun.hasExitTime = true;
        toRun.exitTime = 0.5f;
        toRun.blendDuration = 0.25f;
        toRun.conditions.push_back({"go", animator::ComparisonOperator::Equal, true});
        graph.transitions.push_back(toRun);

        animator::AnimatorTransition back;
        back.id = 2;
        back.sourceStateId = 2;
        back.targetStateId = 1;
        back.blendDuration = backBlend;
        back.conditions.push_back({"back", animator::ComparisonOperator::Equal, true});
        graph.transitions.push_back(back);

        graph.defaultStateId = 1;
        graph.nextStateId = 3;
        graph.nextTransitionId = 3;
        return graph;
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    inline std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    inline std::size_t countOf(const std::string& code, const std::string& needle)
    {
        std::size_t count = 0;
        for (std::size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}
