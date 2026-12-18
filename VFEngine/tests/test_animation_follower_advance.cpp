#include <doctest.h>

#include <animation/AnimationEvaluator.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimatorStateMachine.hpp>
#include <animation/BlendTree.hpp>
#include <animation/RetargetContext.hpp>
#include <animator/AnimatorTypes.hpp>
#include <animator/AnimationEventTypes.hpp>
#include <animator/AnimationLayerTypes.hpp>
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

// VK-1838: RuntimeAnimatorSystem shares one evaluated palette across an instance group (same animator, base state,
// LOD, root-motion flag and 0.05 normalized-time bucket): the first animator leads and runs update(), the others
// copy its palette. Before, a follower never ran at all, so its own time, transitions, fired events and root motion
// froze for as long as it followed. A follower now runs advanceWithoutPose(): update()'s step without the pose, plus
// the root position the full pose would report, sampled from the root bone alone. These cases pin that both paths
// agree, on the evaluator, the blend tree, the state machine and the layer stack, and pin the host wiring as source
// text (it needs the registry and the job system). Fixtures follow test_animation_snapshot_bridge.cpp,
// test_animation_event_delivery.cpp and test_animator_clip_events.cpp.

namespace
{
    namespace fs = std::filesystem;

    constexpr float kRootTolerance = 1e-6f;
    constexpr float kFrame = 1.0f / 60.0f;

    std::string describe(const glm::vec3& v)
    {
        std::ostringstream out;
        out << "(" << v.x << ", " << v.y << ", " << v.z << ")";
        return out.str();
    }

    bool closeTo(const glm::vec3& a, const glm::vec3& b, float tolerance = kRootTolerance)
    {
        return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance && std::abs(a.z - b.z) <= tolerance;
    }

    asset::AssetRef clipRef(uint64_t guid, const std::string& path)
    {
        // A cached path: resolve() returns it without the AssetDatabase, and the loaders below key on it.
        return asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::fromValue(guid), path);
    }

    // One-bone skeleton with bind and inverse bind poses (AnimationEvaluator::loadAnimation needs both).
    resource::SkeletonData makeSkeleton()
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
    resource::AnimationData makeMovingClip(const std::string& name = "walk", const glm::vec3& end = glm::vec3(2.0f, 0.0f, 0.0f),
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
    resource::SkeletonData makeRigSkeleton()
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
    resource::AnimationData makeRigClip()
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
    std::vector<float> tickSweep(float duration)
    {
        std::vector<float> times;
        for (float t = 0.0f; t < duration * 2.5f; t += 0.73f)
            times.push_back(t);
        times.push_back(duration);
        times.push_back(duration * 2.0f);
        return times;
    }

    // evaluateLocalPose(t, root) on one evaluator against sampleRootPosition(t, root) on another loaded the same way.
    // The sampled evaluator walks the times in reverse, so its key-frame hints move the other way.
    void checkEvaluatorRootParity(const resource::AnimationData& clip, const resource::SkeletonData& skeleton,
                                  const animation::RetargetContext* retarget)
    {
        animation::AnimationEvaluator full;
        full.loadAnimation(clip, skeleton, retarget);
        animation::AnimationEvaluator sampled;
        sampled.loadAnimation(clip, skeleton, retarget);

        const std::vector<float> times = tickSweep(clip.duration);
        std::vector<glm::vec3> expected;
        for (float t : times)
        {
            glm::vec3 root(7.0f);
            full.evaluateLocalPose(t, root);
            expected.push_back(root);
        }

        for (std::size_t k = times.size(); k-- > 0;)
        {
            glm::vec3 root(7.0f);
            const bool ok = sampled.sampleRootPosition(times[k], root);
            CHECK(ok);
            CHECK_MESSAGE(closeTo(root, expected[k]),
                          "t=" << times[k] << " sampled " << describe(root) << " full " << describe(expected[k]));
        }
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

    animator::BlendTreeEntry treeEntry(uint64_t guid, const std::string& path, float threshold, const glm::vec2& position)
    {
        animator::BlendTreeEntry entry;
        entry.animationRef = clipRef(guid, path);
        entry.threshold = threshold;
        entry.position = position;
        return entry;
    }

    // evaluate(..., outRootPosition) against sampleRootPosition(...) at one parameter setting, over a time sweep. Both
    // start from a sentinel root, so "left untouched" is compared too.
    void checkBlendTreeRootParity(const animator::BlendTreeData& tree, const animator::AnimatorRuntimeParameters& params,
                                  const resource::SkeletonData& skeleton, const animation::AnimationLoadCallback& loader)
    {
        const animation::BlendTreeEvaluator evaluator{};
        for (float stateTime = 0.0f; stateTime < 3.0f; stateTime += 0.0731f)
        {
            glm::vec3 fullRoot(7.0f);
            const std::vector<glm::mat4> pose = evaluator.evaluate(tree, params, skeleton, stateTime, loader, fullRoot);

            glm::vec3 sampledRoot(7.0f);
            const bool sampled = evaluator.sampleRootPosition(tree, params, skeleton, stateTime, loader, sampledRoot);

            CHECK(sampled == !pose.empty());
            CHECK_MESSAGE(closeTo(sampledRoot, fullRoot),
                          "stateTime=" << stateTime << " sampled " << describe(sampledRoot) << " full " << describe(fullRoot));
        }
    }

    // The first field of the public machine state that differs, or "" when every field is equal.
    std::string machineStateDiff(const animation::AnimatorStateMachineState& a, const animation::AnimatorStateMachineState& b)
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

    std::vector<std::string> firedNames(const animation::AnimatorStateMachine& sm)
    {
        std::vector<std::string> out;
        for (const auto* e : sm.getFiredEvents())
            out.push_back(e->name);
        return out;
    }

    // Walk (1, a clip) and Run (2, a clip or a 1D blend tree of walk and run). Walk -> Run on exit time 0.5 once "go"
    // is set, blended over 0.25 s; Run -> Walk on the "back" trigger, blended over backBlend (0 = instant).
    animator::AnimatorGraph makeTwinGraph(bool runIsBlendTree, float backBlend)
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

    // Twin machines from the same graph, root motion on: one runs update(), the other advanceWithoutPose(). Every
    // frame their machine state, fired events and root-motion delta must agree, and the pose-free twin's palette
    // must stay what initialize() evaluated.
    void runTwinMachines(bool runIsBlendTree, float backBlend)
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        const animator::AnimatorGraph graph = makeTwinGraph(runIsBlendTree, backBlend);

        animation::AnimatorStateMachine full;
        full.initializeFromGraph(graph, &skeleton, clips.loader());
        animation::AnimatorStateMachine sampled;
        sampled.initializeFromGraph(graph, &skeleton, clips.loader());
        REQUIRE(full.isInitialized());
        REQUIRE(sampled.isInitialized());
        full.setRootMotionEnabled(true);
        sampled.setRootMotionEnabled(true);

        const std::vector<glm::mat4> sampledPalette = sampled.getBoneMatrices();
        REQUIRE_FALSE(sampledPalette.empty());

        bool sawBlend = false, sawRun = false, sawBackToWalk = false, sawLoop = false, sawMotion = false;
        int firedCount = 0;

        for (int frame = 0; frame < 320; ++frame)
        {
            if (frame == 80)
            {
                full.setBool("go", true);
                sampled.setBool("go", true);
            }
            if (frame == 200)
            {
                full.setTrigger("back");
                sampled.setTrigger("back");
            }

            const uint32_t stateBefore = full.getMachineState().currentStateId;
            full.update(kFrame);
            sampled.advanceWithoutPose(kFrame);

            const animation::AnimatorStateMachineState& state = full.getMachineState();
            const std::string diff = machineStateDiff(state, sampled.getMachineState());
            CHECK_MESSAGE(diff.empty(), "frame " << frame << ": " << diff);

            const std::vector<std::string> fullFired = firedNames(full);
            const bool sameFired = fullFired == firedNames(sampled);
            CHECK_MESSAGE(sameFired, "frame " << frame << ": fired events differ");
            firedCount += static_cast<int>(fullFired.size());

            const glm::vec3 fullDelta = full.consumeRootMotionDelta();
            const glm::vec3 sampledDelta = sampled.consumeRootMotionDelta();
            CHECK_MESSAGE(closeTo(fullDelta, sampledDelta),
                          "frame " << frame << ": root motion " << describe(fullDelta) << " vs " << describe(sampledDelta));

            const bool paletteKept = sampled.getBoneMatrices() == sampledPalette;
            CHECK_MESSAGE(paletteKept, "frame " << frame << ": advanceWithoutPose changed the palette");

            sawBlend = sawBlend || state.isBlending;
            sawRun = sawRun || state.currentStateId == 2u;
            sawBackToWalk = sawBackToWalk || (stateBefore == 2u && state.currentStateId == 1u);
            sawLoop = sawLoop || state.currentLoopCount > 0u;
            sawMotion = sawMotion || std::abs(fullDelta.x) + std::abs(fullDelta.y) + std::abs(fullDelta.z) > 1e-3f;
        }

        // The run covered what it is meant to cover.
        CHECK(sawBlend);
        CHECK(sawRun);
        CHECK(sawBackToWalk);
        CHECK(sawLoop);
        CHECK(sawMotion);
        CHECK(firedCount > 0);

        // Paused, neither advances nor reports events.
        full.pause();
        sampled.pause();
        for (int frame = 0; frame < 3; ++frame)
        {
            full.update(kFrame);
            sampled.advanceWithoutPose(kFrame);
            CHECK(machineStateDiff(full.getMachineState(), sampled.getMachineState()).empty());
            CHECK(full.getFiredEvents().empty());
            CHECK(sampled.getFiredEvents().empty());
            CHECK(closeTo(full.consumeRootMotionDelta(), sampled.consumeRootMotionDelta()));
        }
    }

    // test_animation_event_delivery.cpp's one-state looping graph and two-layer data.
    animator::AnimatorGraph makeGraph(const std::string& stateName, std::vector<animator::AnimationEvent> events)
    {
        animator::AnimatorGraph graph;
        animator::AnimatorState state;
        state.id = 1;
        state.name = stateName;
        state.animationRef = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0xB1ull));
        state.loop = true;
        state.events = std::move(events);
        graph.states.push_back(std::move(state));
        graph.defaultStateId = 1;
        graph.nextStateId = 2;
        return graph;
    }

    animator::AnimatorData makeTwoLayerData(std::vector<animator::AnimationEvent> baseEvents,
                                            std::vector<animator::AnimationEvent> overlayEvents)
    {
        animator::AnimatorData data;
        data.name = "layered";

        animator::AnimationLayerData base;
        base.name = "Base Layer";
        base.graph = makeGraph("Idle", std::move(baseEvents));
        data.layers.push_back(std::move(base));

        animator::AnimationLayerData overlay;
        overlay.name = "Overlay";
        overlay.graph = makeGraph("Wave", std::move(overlayEvents));
        data.layers.push_back(std::move(overlay));
        return data;
    }

    using LayerEventList = std::vector<std::pair<std::string, uint32_t>>;

    LayerEventList firedNow(const animation::AnimationLayerStack& stack)
    {
        LayerEventList out;
        for (const animation::FiredLayerEvent& fired : stack.getFiredEvents())
        {
            if (fired.event)
                out.emplace_back(fired.event->name, fired.layerIndex);
        }
        return out;
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::size_t countOf(const std::string& code, const std::string& needle)
    {
        std::size_t count = 0;
        for (std::size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("AnimationFollowerAdvance")
{
    TEST_CASE("VK-1838 AnimationEvaluator::sampleRootPosition reports evaluateLocalPose's root on a native rig")
    {
        const auto skeleton = makeRigSkeleton();
        const auto clip = makeRigClip();
        checkEvaluatorRootParity(clip, skeleton, nullptr);

        // The root bone is "Hips" (the shallowest moving bone), reported relative to its bind position (0, 1, 0).
        animation::AnimationEvaluator evaluator;
        evaluator.loadAnimation(clip, skeleton);
        glm::vec3 root(7.0f);
        REQUIRE(evaluator.sampleRootPosition(19.0f, root));
        CHECK(root.x == doctest::Approx(1.3f));
        CHECK(root.y == doctest::Approx(-0.05f));
        CHECK(root.z == doctest::Approx(0.6f));
        // Wrapped: 49 ticks is 19 ticks into the second play.
        glm::vec3 wrapped(7.0f);
        REQUIRE(evaluator.sampleRootPosition(49.0f, wrapped));
        CHECK(closeTo(wrapped, root));
    }

    TEST_CASE("VK-1838 sampleRootPosition leaves the evaluated bones alone")
    {
        const auto skeleton = makeRigSkeleton();
        const auto clip = makeRigClip();

        animation::AnimationEvaluator evaluator;
        evaluator.loadAnimation(clip, skeleton);
        glm::vec3 root(0.0f);
        evaluator.evaluateLocalPose(5.0f, root);

        std::vector<glm::mat4> before;
        for (const auto& bone : evaluator.getEvaluatedBones())
            before.push_back(bone.localTransform);

        glm::vec3 sampled(0.0f);
        REQUIRE(evaluator.sampleRootPosition(23.0f, sampled));

        std::vector<glm::mat4> after;
        for (const auto& bone : evaluator.getEvaluatedBones())
            after.push_back(bone.localTransform);
        const bool untouched = before == after;
        CHECK(untouched);
    }

    TEST_CASE("VK-1838 sampleRootPosition follows the retarget root rule: the last isRoot bone wins")
    {
        const auto skeleton = makeRigSkeleton();
        const auto clip = makeRigClip();

        // Every target bone maps to the same-named source channel.
        animation::RetargetContext context;
        context.legLengthRatio = 1.5f;
        context.perTargetBone.resize(3);
        const char* names[] = {"Armature", "Hips", "Hand"};
        for (std::size_t i = 0; i < 3; ++i)
        {
            context.perTargetBone[i].mapped = true;
            context.perTargetBone[i].sourceBoneName = names[i];
        }
        animation::RetargetBone& hips = context.perTargetBone[1];
        hips.retargetTranslation = true;
        hips.srcBindLocal = glm::vec3(0.0f, 1.0f, 0.0f);
        hips.tgtBindLocal = glm::vec3(0.0f, 0.9f, 0.0f);

        SUBCASE("no root bone: zero")
        {
            checkEvaluatorRootParity(clip, skeleton, &context);
            animation::AnimationEvaluator evaluator;
            evaluator.loadAnimation(clip, skeleton, &context);
            glm::vec3 root(7.0f);
            REQUIRE(evaluator.sampleRootPosition(10.0f, root));
            CHECK(closeTo(root, glm::vec3(0.0f)));
        }

        SUBCASE("the hips are the root")
        {
            hips.isRoot = true;
            checkEvaluatorRootParity(clip, skeleton, &context);

            // At a key: tgtBind + ratio * (src - srcBind) - tgtBind.
            animation::AnimationEvaluator evaluator;
            evaluator.loadAnimation(clip, skeleton, &context);
            glm::vec3 root(7.0f);
            REQUIRE(evaluator.sampleRootPosition(19.0f, root));
            CHECK(root.x == doctest::Approx(1.5f * 1.3f));
            CHECK(root.y == doctest::Approx(1.5f * -0.05f));
            CHECK(root.z == doctest::Approx(1.5f * 0.6f));
        }

        SUBCASE("two root bones: the later one wins")
        {
            hips.isRoot = true;
            animation::RetargetBone& hand = context.perTargetBone[2];
            hand.isRoot = true;
            hand.tgtBindLocal = glm::vec3(0.1f, 0.0f, 0.0f);
            checkEvaluatorRootParity(clip, skeleton, &context);

            // The hand keeps its bind translation (0.3, 0, 0): retargetTranslation is off.
            animation::AnimationEvaluator evaluator;
            evaluator.loadAnimation(clip, skeleton, &context);
            glm::vec3 root(7.0f);
            REQUIRE(evaluator.sampleRootPosition(19.0f, root));
            CHECK(closeTo(root, glm::vec3(0.2f, 0.0f, 0.0f)));
        }
    }

    TEST_CASE("VK-1838 sampleRootPosition fails exactly where evaluateLocalPose does")
    {
        const auto clip = makeRigClip();

        animation::AnimationEvaluator unloaded;
        glm::vec3 root(7.0f);
        CHECK_FALSE(unloaded.sampleRootPosition(3.0f, root));
        CHECK(closeTo(root, glm::vec3(7.0f))); // untouched
        unloaded.evaluateLocalPose(3.0f, root);
        CHECK(closeTo(root, glm::vec3(0.0f))); // the full path reports zero

        // A skeleton without inverse bind poses: loadAnimation refuses it.
        auto broken = makeRigSkeleton();
        broken.inverseBindPoses.clear();
        animation::AnimationEvaluator refused;
        refused.loadAnimation(clip, broken);
        glm::vec3 refusedRoot(7.0f);
        CHECK_FALSE(refused.sampleRootPosition(3.0f, refusedRoot));
        CHECK(closeTo(refusedRoot, glm::vec3(7.0f)));
    }

    TEST_CASE("VK-1838 isLoadedFor matches what loadAnimation would hold")
    {
        const auto skeleton = makeRigSkeleton();
        const auto otherSkeleton = makeRigSkeleton();
        const auto clip = makeRigClip();
        const auto otherClip = makeRigClip();

        animation::RetargetContext sized;
        sized.perTargetBone.resize(skeleton.bones.size());
        animation::RetargetContext wrongSize;
        wrongSize.perTargetBone.resize(skeleton.bones.size() - 1);
        const animation::RetargetContext emptyContext{};

        animation::AnimationEvaluator evaluator;
        CHECK_FALSE(evaluator.isLoadedFor(clip, skeleton));

        evaluator.loadAnimation(clip, skeleton);
        CHECK(evaluator.isLoadedFor(clip, skeleton));
        CHECK_FALSE(evaluator.isLoadedFor(otherClip, skeleton));
        CHECK_FALSE(evaluator.isLoadedFor(clip, otherSkeleton));
        CHECK_FALSE(evaluator.isLoadedFor(clip, skeleton, &sized));
        // loadAnimation ignores an empty or mis-sized context: the load would be native, as now.
        CHECK(evaluator.isLoadedFor(clip, skeleton, &emptyContext));
        CHECK(evaluator.isLoadedFor(clip, skeleton, &wrongSize));

        evaluator.loadAnimation(clip, skeleton, &sized);
        CHECK(evaluator.isLoadedFor(clip, skeleton, &sized));
        CHECK_FALSE(evaluator.isLoadedFor(clip, skeleton));

        evaluator.clear();
        CHECK_FALSE(evaluator.isLoadedFor(clip, skeleton, &sized));
    }

    TEST_CASE("VK-1838 BlendTreeEvaluator::sampleRootPosition reports evaluate's root on a 1D tree")
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;

        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree1D;
        tree.parameterName = "speed";
        tree.entries.push_back(treeEntry(0xD1ull, "idle", 0.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xD2ull, "walk", 1.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xD3ull, "run", 2.0f, glm::vec2(0.0f)));

        // Below the range, between entries, on an entry, between the last two, above the range.
        for (float speed : {-1.0f, 0.5f, 1.0f, 1.7f, 3.0f})
        {
            CAPTURE(speed);
            animator::AnimatorRuntimeParameters params;
            params.setFloat("speed", speed);
            checkBlendTreeRootParity(tree, params, skeleton, clips.loader());
        }
    }

    TEST_CASE("VK-1838 BlendTreeEvaluator::sampleRootPosition reports evaluate's root on a 2D tree")
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;

        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree2D;
        tree.parameterName = "moveX";
        tree.parameterNameY = "moveY";
        tree.entries.push_back(treeEntry(0xD4ull, "idle", 0.0f, glm::vec2(0.0f, 0.0f)));
        tree.entries.push_back(treeEntry(0xD5ull, "walk", 0.0f, glm::vec2(1.0f, 0.0f)));
        tree.entries.push_back(treeEntry(0xD6ull, "strafe", 0.0f, glm::vec2(0.0f, 1.0f)));
        // Entries both paths skip: an invalid reference, and a clip the loader does not know.
        animator::BlendTreeEntry invalidEntry;
        invalidEntry.position = glm::vec2(1.0f, 1.0f);
        tree.entries.push_back(invalidEntry);
        tree.entries.push_back(treeEntry(0xD9ull, "missing", 0.0f, glm::vec2(-1.0f, 0.5f)));

        const std::pair<float, float> settings[] = {{-1.0f, -1.0f}, {0.3f, 0.4f}, {1.0f, 0.0f}, {0.5f, 0.5f}, {2.0f, 2.0f}};
        for (const auto& setting : settings)
        {
            const float x = setting.first;
            const float y = setting.second;
            CAPTURE(x);
            CAPTURE(y);
            animator::AnimatorRuntimeParameters params;
            params.setFloat("moveX", x);
            params.setFloat("moveY", y);
            checkBlendTreeRootParity(tree, params, skeleton, clips.loader());
        }
    }

    TEST_CASE("VK-1838 a blend tree with nothing to sample leaves the root untouched on both paths")
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        animator::AnimatorRuntimeParameters params;
        params.setFloat("speed", 0.5f);

        animator::BlendTreeData missing;
        missing.type = animator::BlendTreeType::BlendTree1D;
        missing.parameterName = "speed";
        missing.entries.push_back(treeEntry(0xD7ull, "missing", 0.0f, glm::vec2(0.0f)));
        missing.entries.push_back(treeEntry(0xD8ull, "alsoMissing", 1.0f, glm::vec2(0.0f)));
        checkBlendTreeRootParity(missing, params, skeleton, clips.loader());

        const animator::BlendTreeData noEntries{};
        checkBlendTreeRootParity(noEntries, params, skeleton, clips.loader());

        const animation::BlendTreeEvaluator evaluator{};
        glm::vec3 root(7.0f);
        CHECK_FALSE(evaluator.sampleRootPosition(missing, params, skeleton, 0.3f, clips.loader(), root));
        CHECK(closeTo(root, glm::vec3(7.0f)));
    }

    TEST_CASE("VK-1838 a state machine advanced without a pose matches update(): state, events and root motion")
    {
        SUBCASE("Run is a clip, instant return") { runTwinMachines(false, 0.0f); }
        SUBCASE("Run is a clip, blended return") { runTwinMachines(false, 0.2f); }
        SUBCASE("Run is a blend tree, instant return") { runTwinMachines(true, 0.0f); }
        SUBCASE("Run is a blend tree, blended return") { runTwinMachines(true, 0.2f); }
    }

    TEST_CASE("VK-1838 a layer stack advanced without a pose matches update() and keeps its palette")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeMovingClip();
        const animation::AnimationLoadCallback loader = [&clip](const std::string&) -> const resource::AnimationData* { return &clip; };

        animator::AnimatorData data = makeTwoLayerData({{"BaseStep", 0.45f, ""}}, {{"Footstep", 0.25f, ""}});
        // A direct-clip layer too, at weight 0.5: its clock advances on both paths.
        animator::AnimationLayerData direct;
        direct.name = "Direct";
        direct.weight = 0.5f;
        direct.sourceMode = animator::LayerSourceMode::DirectClip;
        direct.directClipRef = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0xB3ull));
        direct.directClipSpeed = 1.3f;
        data.layers.push_back(std::move(direct));

        animation::AnimationLayerStack full;
        full.initialize(data, &skeleton, loader);
        animation::AnimationLayerStack sampled;
        sampled.initialize(data, &skeleton, loader);
        REQUIRE(full.getLayerCount() == 3u);
        REQUIRE(sampled.getLayerCount() == 3u);
        full.setRootMotionEnabled(true);
        sampled.setRootMotionEnabled(true);

        // One full update each, so the pose-free twin has a palette to keep.
        full.update(kFrame);
        sampled.update(kFrame);
        static_cast<void>(full.consumeRootMotionDelta());
        static_cast<void>(sampled.consumeRootMotionDelta());
        const std::vector<glm::mat4> sampledPalette = sampled.getBoneMatrices();
        const std::vector<glm::mat4> firstFullPalette = full.getBoneMatrices();
        REQUIRE_FALSE(sampledPalette.empty());

        int firedCount = 0;
        bool sawMotion = false, fullPaletteMoved = false;
        for (int frame = 0; frame < 200; ++frame)
        {
            // Weight the overlay out and back in: both paths skip it the same way.
            if (frame == 90)
            {
                full.setLayerWeight(1, 0.0f);
                sampled.setLayerWeight(1, 0.0f);
            }
            if (frame == 130)
            {
                full.setLayerWeight(1, 1.0f);
                sampled.setLayerWeight(1, 1.0f);
            }

            full.update(kFrame);
            sampled.advanceWithoutPose(kFrame);

            const LayerEventList fullFired = firedNow(full);
            const bool sameFired = fullFired == firedNow(sampled);
            CHECK_MESSAGE(sameFired, "frame " << frame << ": fired events differ");
            firedCount += static_cast<int>(fullFired.size());

            for (uint32_t layer = 0; layer < 2; ++layer)
            {
                const auto* fullMachine = full.getLayerStateMachine(layer);
                const auto* sampledMachine = sampled.getLayerStateMachine(layer);
                REQUIRE(fullMachine != nullptr);
                REQUIRE(sampledMachine != nullptr);
                const std::string diff = machineStateDiff(fullMachine->getMachineState(), sampledMachine->getMachineState());
                CHECK_MESSAGE(diff.empty(), "frame " << frame << " layer " << layer << ": " << diff);
            }
            CHECK(full.getLayers()[2].clipTime == sampled.getLayers()[2].clipTime);

            const glm::vec3 fullDelta = full.consumeRootMotionDelta();
            const glm::vec3 sampledDelta = sampled.consumeRootMotionDelta();
            CHECK_MESSAGE(closeTo(fullDelta, sampledDelta),
                          "frame " << frame << ": root motion " << describe(fullDelta) << " vs " << describe(sampledDelta));
            sawMotion = sawMotion || std::abs(fullDelta.x) > 1e-3f;

            const bool paletteKept = sampled.getBoneMatrices() == sampledPalette;
            CHECK_MESSAGE(paletteKept, "frame " << frame << ": advanceWithoutPose changed the palette");
            fullPaletteMoved = fullPaletteMoved || full.getBoneMatrices() != firstFullPalette;
        }

        CHECK(firedCount > 0);
        CHECK(sawMotion);
        CHECK(fullPaletteMoved); // the full twin's pose did move, so "kept" above means something
    }

    TEST_CASE("VK-1838 RuntimeAnimatorSystem keys groups by root motion and advances followers without a pose")
    {
        const std::string systemSource = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystem.cpp");
        CHECK(systemSource.find("uint64_tRuntimeAnimatorSystem::computeInstanceGroupKey(conststd::string&animatorPath,uint32_tstateId,"
                          "uint8_tlodLevel,floatnormalizedTime,boolrootMotion)const{") != std::string::npos);
        CHECK(systemSource.find("key=key*0x9E3779B97F4A7C15ULL+static_cast<uint64_t>(rootMotion?1u:0u);returnkey;}") != std::string::npos);

        const std::string eval = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp");
        CHECK(countOf(eval, "computeInstanceGroupKey(") == 1u);
        CHECK(eval.find("computeInstanceGroupKey(animatorPath,currentState->id,candidate.lodLevel,normalizedTime,"
                        "baseSM->isRootMotionEnabled());") != std::string::npos);

        // Leaders update and followers advance in the same pass; the follower palette copy stays after the join.
        CHECK(countOf(eval, "->advanceWithoutPose(deltaTime);") == 1u);
        CHECK(countOf(eval, "->update(deltaTime);") == 1u);
        const std::size_t advance = eval.find("followersToSync[i-leaderCount].second->advanceWithoutPose(deltaTime);");
        const std::size_t paletteCopy = eval.find("followerIt->second->getMutableBoneMatrices()=leaderMatrices;");
        REQUIRE(advance != std::string::npos);
        REQUIRE(paletteCopy != std::string::npos);
        CHECK(advance < paletteCopy);
    }

    TEST_CASE("VK-1838 every clip reference of an animator is resolved on the main thread before its stack is built")
    {
        // AssetRef::resolve() caches its path without a lock, and one AnimatorData is shared by every entity that plays
        // it. A state's clips are first resolved when a machine enters the state, inside the parallel animator pass,
        // so the init resolves them all first (review finding on VK-1838).
        const std::string init = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemInit.cpp");
        CHECK(countOf(init, "resolveClipRefs(*animatorData);") == 1u);
        CHECK(init.find("resolveClipRefs(*animatorData);autolayerStack=std::make_unique<AnimationLayerStack>();"
                        "layerStack->initialize(*animatorData,skeleton,") != std::string::npos);
        CHECK(init.find("resolveClipRefs(data.graph);for(constanimator::AnimationLayerData&layer:data.layers){"
                        "if(layer.directClipRef.isValid())static_cast<void>(layer.directClipRef.resolve());"
                        "resolveClipRefs(layer.graph);}") != std::string::npos);
        CHECK(init.find("if(state.animationRef.isValid())static_cast<void>(state.animationRef.resolve());") != std::string::npos);
        CHECK(init.find("for(constanimator::BlendTreeEntry&entry:state.blendTree->entries){"
                        "if(entry.animationRef.isValid())static_cast<void>(entry.animationRef.resolve());}") != std::string::npos);

        // A failed lookup writes nothing (the cache is already empty), so concurrent lookups of a missing clip do not race.
        const std::string assetRef = compactSource("VFEngine/utilities/asset/AssetRef.cpp");
        CHECK(assetRef.find("if(!cachedPath.empty())cachedPath.clear();") != std::string::npos);
    }
}
