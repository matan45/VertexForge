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

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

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
    using namespace animation_fixtures;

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

    TEST_CASE("VK-1838 RuntimeAnimatorSystem groups by pose key and advances followers without a pose")
    {
        const std::string eval = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp");
        // VK-1853: the whole pose key decides (test_animation_pose_key.cpp); a stack without one leads alone.
        CHECK(countOf(eval, "poseKeys[i]=evalCandidates[i].anim->makePoseKey();") == 1u);
        CHECK(eval.find("if(!poseKeys[i]){leadersToEvaluate.push_back({candidate.entity,candidate.anim});continue;}"
                        "auto&group=instanceGroups[*poseKeys[i]];") != std::string::npos);

        // Leaders update and followers advance in the same pass; the follower palette copy stays after the join.
        // The second call (VK-1850) advances the stacks that get no pose this frame.
        CHECK(countOf(eval, "->advanceWithoutPose(deltaTime);") == 2u);
        CHECK(countOf(eval, "->update(deltaTime);") == 1u);
        const std::size_t advance = eval.find("followersToSync[i-leaderCount].second->advanceWithoutPose(deltaTime);");
        const std::size_t paletteCopy = eval.find("followerIt->second->getMutableBoneMatrices()=leaderMatrices;");
        REQUIRE(advance != std::string::npos);
        REQUIRE(paletteCopy != std::string::npos);
        CHECK(advance < paletteCopy);
    }

    TEST_CASE("VK-1838 every clip reference of an animator is resolved on the main thread before its stack is built")
    {
        // One AnimatorData is shared by every entity that plays it. A state's clips are looked up when a machine enters
        // the state, inside the parallel animator pass. The first resolve() of a reference writes to it and locks the
        // asset database, so the init resolves them all first (review finding on VK-1838).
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

        // Why a lookup in that pass is safe, also of a missing clip: resolve() writes one atomic pointer, once, and what
        // it points to is atomic and never freed. test_asset_ref_paths runs both ("VK-1838: ...").
        const std::string assetRef = compactSource("VFEngine/utilities/asset/AssetRef.cpp");
        CHECK(assetRef.find("conststd::atomic_ref<constAssetPathSlot*>found(slot);"
                            "constAssetPathSlot*known=found.load(std::memory_order_acquire);if(!known){") != std::string::npos);
        CHECK(countOf(assetRef, "found.store(known,std::memory_order_release);") == 1u);
        const std::string database = compactSource("VFEngine/utilities/asset/AssetDatabase.hpp");
        CHECK(database.find("structAssetPathSlot{std::atomic<conststd::string*>path{nullptr};};") != std::string::npos);
    }
}
