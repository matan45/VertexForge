#include <doctest.h>

#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimationPoseKey.hpp>

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1853: an instance-group follower shows its leader's palette. The group key held only the animator, the base state,
// the LOD, the state's normalized time and the root-motion flag, so units with other blend-tree parameters, overlay
// layers, clip phases or skeletons showed the leader's pose. AnimationLayerStack::makePoseKey() now names everything
// the composed pose depends on.

namespace
{
    using namespace animation_fixtures;
    using animation::AnimationLayerStack;
    using animation::AnimationPoseKey;

    animator::AnimatorGraph clipGraph(uint64_t guid, const std::string& path)
    {
        animator::AnimatorGraph graph;
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Only";
        state.animationRef = clipRef(guid, path);
        graph.states.push_back(state);
        graph.defaultStateId = 1;
        return graph;
    }

    // One state: a 1D tree over "speed" from `slow` (0) to run (1).
    animator::AnimatorGraph treeGraph(const std::string& slow)
    {
        animator::AnimatorGraph graph;
        graph.parameters.push_back({"speed", animator::AnimatorParameterType::Float, 0.0f});
        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree1D;
        tree.parameterName = "speed";
        tree.entries.push_back(treeEntry(0xD1ull, slow, 0.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0xD2ull, "run", 1.0f, glm::vec2(0.0f)));
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Locomotion";
        state.blendTree = tree;
        graph.states.push_back(state);
        graph.defaultStateId = 1;
        return graph;
    }

    // One state: a 2D tree whose `count` entries share one position, so each weighs 1 / count.
    animator::AnimatorGraph crowdedTreeGraph(uint64_t count)
    {
        animator::AnimatorGraph graph;
        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree2D;
        for (uint64_t i = 0; i < count; ++i)
            tree.entries.push_back(treeEntry(0xE00ull + i, "walk", 0.0f, glm::vec2(0.0f)));
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Crowded";
        state.blendTree = tree;
        graph.states.push_back(state);
        graph.defaultStateId = 1;
        return graph;
    }

    animator::AnimatorData singleGraph(const animator::AnimatorGraph& graph)
    {
        animator::AnimatorData data;
        data.graph = graph;
        return data;
    }

    // A walking base layer under one overlay: a state machine or a direct clip, both "strafe".
    animator::AnimatorData withOverlay(animator::LayerSourceMode mode)
    {
        animator::AnimatorData data;
        animator::AnimationLayerData base;
        base.graph = clipGraph(0xC1ull, "walk");
        data.layers.push_back(base);

        animator::AnimationLayerData overlay;
        overlay.name = "Overlay";
        overlay.sourceMode = mode;
        if (mode == animator::LayerSourceMode::StateMachine)
            overlay.graph = clipGraph(0xC4ull, "strafe");
        else
            overlay.directClipRef = clipRef(0xC4ull, "strafe");
        data.layers.push_back(overlay);
        return data;
    }

    struct Rig
    {
        ClipLibrary clips;
        resource::SkeletonData skeleton = makeSkeleton();

        std::unique_ptr<AnimationLayerStack> make(const animator::AnimatorData& data) const
        {
            return make(data, skeleton);
        }

        std::unique_ptr<AnimationLayerStack> make(const animator::AnimatorData& data, const resource::SkeletonData& bones) const
        {
            auto stack = std::make_unique<AnimationLayerStack>();
            stack->initialize(data, &bones, clips.loader());
            return stack;
        }
    };

    bool sharePose(const AnimationLayerStack& a, const AnimationLayerStack& b)
    {
        const std::optional<AnimationPoseKey> keyA = a.makePoseKey();
        const std::optional<AnimationPoseKey> keyB = b.makePoseKey();
        REQUIRE(keyA.has_value());
        REQUIRE(keyB.has_value());
        const bool equal = *keyA == *keyB;
        if (equal)
            CHECK(AnimationPoseKey::Hash{}(*keyA) == AnimationPoseKey::Hash{}(*keyB));
        return equal;
    }

    // Seconds for a clip state, cycles for a blend tree (VK-1875).
    void seek(AnimationLayerStack& stack, float stateTime)
    {
        animation::AnimatorStateMachineState state = stack.getBaseStateMachine()->getMachineState();
        state.stateTime = stateTime;
        stack.getBaseStateMachine()->setMachineState(state);
    }
}

TEST_SUITE("VK-1853 animation pose key")
{
    TEST_CASE("VK-1853 the same animator, skeleton and playback share a pose")
    {
        const Rig rig;
        const animator::AnimatorData data = singleGraph(clipGraph(0xC1ull, "walk"));
        const auto a = rig.make(data);
        const auto b = rig.make(data);
        CHECK(sharePose(*a, *b));

        // walk lasts 1 s, so a phase step is 0.05 s.
        a->update(0.51f);
        b->update(0.53f);
        CHECK(sharePose(*a, *b));
        b->update(0.05f);
        CHECK_FALSE(sharePose(*a, *b));
    }

    TEST_CASE("VK-1853 another animator, skeleton or root-motion setting is another pose")
    {
        const Rig rig;
        const animator::AnimatorData data = singleGraph(clipGraph(0xC1ull, "walk"));
        const auto a = rig.make(data);

        const animator::AnimatorData otherData = data;
        CHECK_FALSE(sharePose(*a, *rig.make(otherData)));

        const resource::SkeletonData otherSkeleton = makeRigSkeleton();
        CHECK_FALSE(sharePose(*a, *rig.make(data, otherSkeleton)));

        const auto rootMotion = rig.make(data);
        rootMotion->setRootMotionEnabled(true);
        CHECK_FALSE(sharePose(*a, *rootMotion));
    }

    TEST_CASE("VK-1853 blend-tree parameters split a group only when they change the weights")
    {
        const Rig rig;
        const animator::AnimatorData data = singleGraph(treeGraph("walk"));
        const auto a = rig.make(data);
        const auto b = rig.make(data);
        CHECK(sharePose(*a, *b));

        b->setFloat("speed", 0.5f);
        CHECK_FALSE(sharePose(*a, *b));
        a->setFloat("speed", 0.505f); // the same 1/32 step
        CHECK(sharePose(*a, *b));

        // Both past the last threshold: the same single clip.
        a->setFloat("speed", 1.0f);
        b->setFloat("speed", 7.0f);
        CHECK(sharePose(*a, *b));

        // A weight below half a step does not split a unit that is almost at rest.
        a->setFloat("speed", 0.0f);
        b->setFloat("speed", 0.01f);
        CHECK(sharePose(*a, *b));
    }

    TEST_CASE("VK-1875 the clips of a tree share its phase")
    {
        // idle lasts 1.5 s and run 0.8 s. A phase step is 0.05 of a cycle whichever of them plays.
        const Rig rig;
        const animator::AnimatorData data = singleGraph(treeGraph("idle"));
        const auto a = rig.make(data);
        const auto b = rig.make(data);
        seek(*a, 0.01f);
        for (const float speed : {0.0f, 0.5f, 1.0f}) // idle only, both, run only
        {
            CAPTURE(speed);
            a->setFloat("speed", speed);
            b->setFloat("speed", speed);
            seek(*b, 0.06f);
            CHECK_FALSE(sharePose(*a, *b));
            seek(*b, 0.04f);
            CHECK(sharePose(*a, *b));
        }
    }

    TEST_CASE("VK-1853 an overlay layer is part of the pose while it has weight")
    {
        const Rig rig;
        for (const auto mode : {animator::LayerSourceMode::StateMachine, animator::LayerSourceMode::DirectClip})
        {
            CAPTURE(static_cast<int>(mode));
            const animator::AnimatorData data = withOverlay(mode);
            const auto a = rig.make(data);
            const auto b = rig.make(data);
            CHECK(sharePose(*a, *b));

            b->setLayerWeight(1, 0.5f);
            CHECK_FALSE(sharePose(*a, *b));
            a->setLayerWeight(1, 0.5f);
            CHECK(sharePose(*a, *b));

            // Only b's overlay plays on: a's is weighted out while the base layers advance together.
            a->setLayerWeight(1, 0.0f);
            a->update(0.3f);
            b->update(0.3f);
            a->setLayerWeight(1, 0.5f);
            CHECK_FALSE(sharePose(*a, *b));

            // Weighted out on both sides, its time no longer matters.
            a->setLayerWeight(1, 0.0f);
            b->setLayerWeight(1, 0.0f);
            CHECK(sharePose(*a, *b));
        }
    }

    TEST_CASE("VK-1853 a pose that cannot be named is never shared")
    {
        const Rig rig;
        const animator::AnimatorData walk = singleGraph(clipGraph(0xC1ull, "walk"));

        CHECK_FALSE(AnimationLayerStack{}.makePoseKey().has_value());

        SUBCASE("paused")
        {
            const auto stack = rig.make(walk);
            stack->getBaseStateMachine()->pause();
            CHECK_FALSE(stack->makePoseKey().has_value());
            stack->getBaseStateMachine()->play();
            CHECK(stack->makePoseKey().has_value());
        }
        SUBCASE("blending")
        {
            const animator::AnimatorData twin = singleGraph(makeTwinGraph(false, 0.25f));
            const auto stack = rig.make(twin);
            CHECK(stack->makePoseKey().has_value());
            stack->getBaseStateMachine()->forceTransitionTo(2u, 0.25f);
            REQUIRE(stack->getBaseStateMachine()->isBlending());
            CHECK_FALSE(stack->makePoseKey().has_value());
        }
        SUBCASE("a clip that does not load")
        {
            const animator::AnimatorData missing = singleGraph(clipGraph(0xC9ull, "missing"));
            CHECK_FALSE(rig.make(missing)->makePoseKey().has_value());
        }
        SUBCASE("a direct clip as the base layer")
        {
            animator::AnimatorData direct = withOverlay(animator::LayerSourceMode::DirectClip);
            direct.layers.erase(direct.layers.begin());
            CHECK_FALSE(rig.make(direct)->makePoseKey().has_value());
        }
        SUBCASE("a paused overlay with weight")
        {
            const animator::AnimatorData data = withOverlay(animator::LayerSourceMode::StateMachine);
            const auto stack = rig.make(data);
            stack->getLayerStateMachine(1)->pause();
            CHECK_FALSE(stack->makePoseKey().has_value());
            stack->setLayerWeight(1, 0.0f);
            CHECK(stack->makePoseKey().has_value());
        }
        SUBCASE("more clips than a key holds")
        {
            const animator::AnimatorData fits = singleGraph(crowdedTreeGraph(20));
            CHECK(rig.make(fits)->makePoseKey().has_value());
            const animator::AnimatorData tooMany = singleGraph(crowdedTreeGraph(25));
            CHECK_FALSE(rig.make(tooMany)->makePoseKey().has_value());
        }
        SUBCASE("many clips that are each too light to name")
        {
            const animator::AnimatorData light = singleGraph(crowdedTreeGraph(100));
            CHECK_FALSE(rig.make(light)->makePoseKey().has_value());
        }
    }

    TEST_CASE("VK-1853 stacks with equal keys have nearly equal palettes")
    {
        // The root of walk moves 2 units per cycle and run's 4, so one phase step is at most 0.2 units and one weight
        // step at most 0.125.
        constexpr float kTolerance = 0.4f;
        const Rig rig;
        const animator::AnimatorData data = singleGraph(treeGraph("walk"));
        const auto a = rig.make(data);
        const auto b = rig.make(data);

        std::mt19937 random(1853);
        const auto between = [&random](float low, float high)
        {
            return low + (high - low) * (static_cast<float>(random() % 10001u) / 10000.0f);
        };

        int shared = 0;
        int split = 0;
        for (int i = 0; i < 2000; ++i)
        {
            // Inside one cycle, so neither phase wraps.
            const float time = between(0.05f, 0.9f);
            const float speed = between(0.0f, 1.0f);
            seek(*a, time);
            seek(*b, time + between(-0.04f, 0.04f));
            a->setFloat("speed", speed);
            b->setFloat("speed", speed + between(-0.03f, 0.03f));

            if (!sharePose(*a, *b))
            {
                ++split;
                continue;
            }
            ++shared;
            a->update(0.0f);
            b->update(0.0f);
            REQUIRE(a->getBoneMatrices().size() == 1u);
            REQUIRE(b->getBoneMatrices().size() == 1u);
            const glm::vec3 rootA(a->getBoneMatrices()[0][3]);
            const glm::vec3 rootB(b->getBoneMatrices()[0][3]);
            CHECK_MESSAGE(closeTo(rootA, rootB, kTolerance), "pair " << i << ": " << describe(rootA) << " vs " << describe(rootB));
        }
        CHECK(shared > 100);
        CHECK(split > 100);
    }

    TEST_CASE("VK-1853 the phase follows the evaluator's wrap")
    {
        resource::AnimationData clip = makeMovingClip("clip", glm::vec3(1.0f), 24.0f, 24.0f); // 1 s
        CHECK(animation::posePhaseBucket(clip, 0.0f) == 0u);
        CHECK(animation::posePhaseBucket(clip, 0.26f) == 5u);
        CHECK(animation::posePhaseBucket(clip, 2.26f) == 5u);
        CHECK(animation::posePhaseBucket(clip, 0.999f) == 19u);
        CHECK(animation::posePhaseBucket(clip, 1.0f) == 19u); // a held one-shot shows its last key (VK-1879)

        clip.ticksPerSecond = 0.0f; // 24, as in the evaluator
        CHECK(animation::posePhaseBucket(clip, 0.26f) == 5u);
        clip.duration = 0.0f;
        CHECK(animation::posePhaseBucket(clip, 3.0f) == 0u);
    }
}
