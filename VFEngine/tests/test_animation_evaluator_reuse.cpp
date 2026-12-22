#include <doctest.h>

#include <animation/AnimationEvaluator.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimatorStateMachine.hpp>
#include <animation/BlendTree.hpp>
#include <animation/RetargetContext.hpp>

#include <glm/glm.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1852: every pose evaluation reloaded its clip into the evaluator (a string map, per-bone tables, key-frame
// hints), a blend tree once per contributing clip. The evaluators now stay loaded and reload only for another clip,
// skeleton or retarget context. These cases pin that a kept evaluator reports exactly (==) what a fresh one does, that
// a steady state loads nothing, and that a machine initialized again does not trust the addresses it knew.

namespace
{
    using namespace animation_fixtures;

    uint64_t loads() { return animation::AnimationEvaluator::getTotalLoadCount(); }

    // Forward past the clip's end, then backward, then jumping about.
    std::vector<float> mixedTimes(float duration)
    {
        std::vector<float> times = tickSweep(duration);
        const std::vector<float> forward = times;
        times.insert(times.end(), forward.rbegin(), forward.rend());
        for (int i = 0; i < 60; ++i)
            times.push_back(static_cast<float>((i * 37) % 60) / 60.0f * duration);
        return times;
    }

    // One evaluator kept across all times against one loaded afresh for each.
    void checkWarmEqualsFresh(const resource::AnimationData& clip, const resource::SkeletonData& skeleton,
                              const animation::RetargetContext* retarget)
    {
        animation::AnimationEvaluator warm;
        for (float t : mixedTimes(clip.duration))
        {
            CAPTURE(t);
            warm.ensureLoaded(clip, skeleton, retarget);
            animation::AnimationEvaluator fresh;
            fresh.loadAnimation(clip, skeleton, retarget);

            glm::vec3 warmRoot(7.0f), freshRoot(7.0f);
            const auto warmPose = warm.evaluatePose(t, warmRoot);
            const auto freshPose = fresh.evaluatePose(t, freshRoot);
            REQUIRE_FALSE(freshPose.empty());
            const bool samePose = warmPose == freshPose;
            const bool sameRoot = warmRoot == freshRoot;
            // Without the root overload the root bone is not pinned, so this is another pose than the one above.
            const bool samePlainPose = warm.evaluatePose(t) == fresh.evaluatePose(t);
            CHECK(samePose);
            CHECK(sameRoot);
            CHECK(samePlainPose);

            glm::vec3 sampled(7.0f);
            REQUIRE(warm.sampleRootPosition(t, sampled));
            const bool sameSample = sampled == freshRoot;
            CHECK(sameSample);
        }
    }

    animator::BlendTreeData speedTree()
    {
        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree1D;
        tree.parameterName = "speed";
        tree.entries.push_back(treeEntry(0xE1ull, "idle", 0.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xE2ull, "walk", 1.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xE3ull, "run", 2.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xE4ull, "walk", 3.0f, glm::vec2(0.0f))); // the same clip again
        return tree;
    }

    // Runs a machine through Walk, the blend, Run and back. Its palette must equal, every frame, that of a machine
    // built for that frame alone and given the same machine state.
    void checkMachineEqualsFresh(bool runIsBlendTree, float backBlend)
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        const animator::AnimatorGraph graph = makeTwinGraph(runIsBlendTree, backBlend);

        animation::AnimatorStateMachine machine;
        machine.initializeFromGraph(graph, &skeleton, clips.loader());
        REQUIRE(machine.isInitialized());

        bool sawBlend = false, sawRun = false, sawBack = false;
        uint64_t machineLoads = 0;
        for (int frame = 0; frame < 320; ++frame)
        {
            if (frame == 80)
                machine.setBool("go", true);
            if (frame == 200)
                machine.setTrigger("back");

            const uint32_t stateBefore = machine.getMachineState().currentStateId;
            const uint64_t before = loads();
            machine.update(kFrame);
            machineLoads += loads() - before;

            // Without "go" and "back" the reference starts no transition of its own; a zero step only evaluates.
            animation::AnimatorStateMachine reference;
            reference.initializeFromGraph(graph, &skeleton, clips.loader());
            reference.setMachineState(machine.getMachineState());
            reference.update(0.0f);
            const bool same = machine.getBoneMatrices() == reference.getBoneMatrices();
            CHECK_MESSAGE(same, "frame " << frame << ": the kept evaluators changed the pose");

            const auto& state = machine.getMachineState();
            sawBlend = sawBlend || state.isBlending;
            sawRun = sawRun || state.currentStateId == 2u;
            sawBack = sawBack || (stateBefore == 2u && state.currentStateId == 1u);
        }
        CHECK(sawBlend);
        CHECK(sawRun);
        CHECK(sawBack);
        // Only the transitions loaded anything: a few clips each, where every one of the 320 frames used to.
        CHECK(machineLoads > 0u);
        CHECK(machineLoads <= 16u);
    }
}

TEST_SUITE("AnimationEvaluatorReuse")
{
    TEST_CASE("VK-1852 a kept evaluator reports exactly what a freshly loaded one does")
    {
        const auto skeleton = makeRigSkeleton();
        const auto clip = makeRigClip();

        SUBCASE("native")
        {
            checkWarmEqualsFresh(clip, skeleton, nullptr);
        }
        SUBCASE("retargeted")
        {
            animation::RetargetContext context;
            context.legLengthRatio = 1.5f;
            context.perTargetBone.resize(3);
            const char* names[] = {"Armature", "Hips", "Hand"};
            for (std::size_t i = 0; i < 3; ++i)
            {
                context.perTargetBone[i].mapped = true;
                context.perTargetBone[i].sourceBoneName = names[i];
            }
            context.perTargetBone[1].isRoot = true;
            context.perTargetBone[1].retargetTranslation = true;
            context.perTargetBone[1].srcBindLocal = glm::vec3(0.0f, 1.0f, 0.0f);
            context.perTargetBone[1].tgtBindLocal = glm::vec3(0.0f, 0.9f, 0.0f);
            checkWarmEqualsFresh(clip, skeleton, &context);
        }
    }

    TEST_CASE("VK-1852 ensureLoaded loads only for another clip, skeleton or context; loadAnimation always loads")
    {
        const auto skeleton = makeRigSkeleton();
        const auto otherSkeleton = makeRigSkeleton();
        const auto clip = makeRigClip();
        const auto otherClip = makeRigClip();
        animation::RetargetContext context;
        context.perTargetBone.resize(skeleton.bones.size());

        animation::AnimationEvaluator evaluator;
        const uint64_t start = loads();
        CHECK(evaluator.ensureLoaded(clip, skeleton));
        CHECK_FALSE(evaluator.ensureLoaded(clip, skeleton));
        CHECK(loads() - start == 1u);

        CHECK(evaluator.ensureLoaded(otherClip, skeleton));
        CHECK(evaluator.ensureLoaded(otherClip, otherSkeleton));
        CHECK(evaluator.ensureLoaded(otherClip, otherSkeleton, &context));
        CHECK_FALSE(evaluator.ensureLoaded(otherClip, otherSkeleton, &context));
        CHECK(evaluator.ensureLoaded(otherClip, otherSkeleton));
        CHECK(loads() - start == 5u);

        // The mesh preview refills its clip in place and calls this.
        evaluator.loadAnimation(otherClip, otherSkeleton);
        CHECK(loads() - start == 6u);

        evaluator.clear();
        CHECK(evaluator.ensureLoaded(otherClip, otherSkeleton));
    }

    TEST_CASE("VK-1852 a blend tree gives the same pose and root with a kept cache, which holds only what contributes")
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        const animator::BlendTreeData tree = speedTree();
        const animation::BlendTreeEvaluator evaluator{};
        animation::BlendTreeClipCache cache;

        float stateTime = 0.0f;
        // Between two entries, on an entry, across the range and back, the last two entries share a clip.
        const std::pair<float, std::size_t> settings[] = {{0.4f, 2u}, {0.6f, 2u}, {1.0f, 1u}, {1.5f, 2u}, {2.5f, 2u},
                                                          {3.0f, 1u}, {0.0f, 1u}, {1.7f, 2u}, {0.2f, 2u}};
        for (const auto& setting : settings)
        {
            const float speed = setting.first;
            const std::size_t contributing = setting.second;
            CAPTURE(speed);
            animator::AnimatorRuntimeParameters params;
            params.setFloat("speed", speed);

            for (int i = 0; i < 20; ++i, stateTime += 0.0731f)
            {
                const uint64_t before = loads();
                glm::vec3 cachedRoot(7.0f);
                const auto cached = evaluator.evaluate(tree, params, skeleton, stateTime, clips.loader(), cachedRoot,
                                                       nullptr, &cache);
                const uint64_t cachedLoads = loads() - before;
                glm::vec3 freshRoot(7.0f);
                const auto fresh = evaluator.evaluate(tree, params, skeleton, stateTime, clips.loader(), freshRoot);

                REQUIRE_FALSE(fresh.empty());
                const bool samePose = cached == fresh;
                const bool sameRoot = cachedRoot == freshRoot;
                CHECK(samePose);
                CHECK(sameRoot);
                CHECK(cache.size() == contributing);
                if (i > 0)
                    CHECK(cachedLoads == 0u);

                glm::vec3 sampledRoot(7.0f), freshSampledRoot(7.0f);
                const uint64_t beforeSample = loads();
                CHECK(evaluator.sampleRootPosition(tree, params, skeleton, stateTime, clips.loader(), sampledRoot,
                                                   nullptr, &cache));
                CHECK(loads() == beforeSample); // the sampler and the pose share the cache
                CHECK(evaluator.sampleRootPosition(tree, params, skeleton, stateTime, clips.loader(), freshSampledRoot));
                const bool sameSample = sampledRoot == freshSampledRoot;
                CHECK(sameSample);
            }
        }

        // A smaller tree through the same cache drops the entries it does not have; an empty one drops all.
        animator::BlendTreeData oneEntry = tree;
        oneEntry.entries.resize(1);
        animator::AnimatorRuntimeParameters params;
        params.setFloat("speed", 0.0f);
        static_cast<void>(evaluator.evaluate(oneEntry, params, skeleton, 0.1f, clips.loader(), nullptr, &cache));
        CHECK(cache.size() == 1u);
        static_cast<void>(evaluator.evaluate(animator::BlendTreeData{}, params, skeleton, 0.1f, clips.loader(), nullptr,
                                             &cache));
        CHECK(cache.size() == 0u);
    }

    TEST_CASE("VK-1852 a state machine's kept evaluators never change its pose, through every kind of transition")
    {
        SUBCASE("clip to clip, instant return") { checkMachineEqualsFresh(false, 0.0f); }
        SUBCASE("clip to clip, blended return") { checkMachineEqualsFresh(false, 0.2f); }
        SUBCASE("clip to blend tree, instant return") { checkMachineEqualsFresh(true, 0.0f); }
        SUBCASE("clip to blend tree, blended return") { checkMachineEqualsFresh(true, 0.2f); }
    }

    TEST_CASE("VK-1852 a steady state loads no clip, posed or not")
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        animator::AnimatorGraph graph = makeTwinGraph(true, 0.0f);
        bool posed = true;
        SUBCASE("a clip, posed") {}
        SUBCASE("a clip, advanced without a pose") { posed = false; }
        SUBCASE("a blend tree, posed") { graph.defaultStateId = 2; }
        SUBCASE("a blend tree, advanced without a pose")
        {
            graph.defaultStateId = 2;
            posed = false;
        }

        animation::AnimatorStateMachine machine;
        machine.initializeFromGraph(graph, &skeleton, clips.loader());
        REQUIRE(machine.isInitialized());
        machine.setRootMotionEnabled(true);
        machine.update(kFrame);

        const uint64_t before = loads();
        for (int frame = 0; frame < 100; ++frame)
        {
            if (posed)
                machine.update(kFrame);
            else
                machine.advanceWithoutPose(kFrame);
        }
        CHECK(loads() == before);
        CHECK(machine.getMachineState().currentLoopCount > 0u);
    }

    TEST_CASE("VK-1852 a machine initialized again loads its clip again, although the clip has the same address")
    {
        const auto skeleton = makeSkeleton();
        ClipLibrary clips;
        const animator::AnimatorGraph graph = makeTwinGraph(false, 0.0f);

        animation::AnimatorStateMachine machine;
        machine.initializeFromGraph(graph, &skeleton, clips.loader());
        machine.update(kFrame);

        // Same clip object, other channels: the tables of the first load would now name the wrong channel.
        resource::BoneAnimation other;
        other.boneName = "Other";
        other.positionKeys = {{0.0f, glm::vec3(9.0f)}, {24.0f, glm::vec3(9.0f)}};
        clips.walk.channels.insert(clips.walk.channels.begin(), other);

        machine.initializeFromGraph(graph, &skeleton, clips.loader());
        machine.update(kFrame);
        animation::AnimatorStateMachine fresh;
        fresh.initializeFromGraph(graph, &skeleton, clips.loader());
        fresh.update(kFrame);
        REQUIRE_FALSE(fresh.getBoneMatrices().empty());
        const bool same = machine.getBoneMatrices() == fresh.getBoneMatrices();
        CHECK(same);
    }
}
