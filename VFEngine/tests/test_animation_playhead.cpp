#include <doctest.h>

#include <animation/AnimationBlender.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/PlayheadMath.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <events/animation/AnimationSnapshotEvents.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// The playhead rules of the state machine, one bug each: root motion lost at every wrap and transition (VK-1869), events
// of a restored machine (VK-1871), events of a state left in the same frame (VK-1872), blend trees cut at their first
// clip's length (VK-1875), masks that match nothing (VK-1878) and one-shots that end on frame 0 (VK-1879).
// Fixture clips: walk 1 s, root x 0 to 2; run 0.8 s, root z 0 to 4 with a 0.3 bob in y; idle 1.5 s, root z 0 to 0.1;
// strafe 1.2 s, root x 0 to -1.5.

namespace
{
    using namespace animation_fixtures;
    using animation::AnimationLayerStack;
    using animation::AnimatorStateMachine;

    constexpr float kSum = 1e-3f; // rounding summed over a few hundred frames

    animator::AnimatorState clipState(uint32_t id, const std::string& name, const std::string& clip, bool loop)
    {
        animator::AnimatorState state;
        state.id = id;
        state.name = name;
        state.animationRef = clipRef(0x1000ull + id, clip);
        state.loop = loop;
        return state;
    }

    // A 1D tree over "speed" from `slow` (0) to run (1).
    animator::AnimatorState treeState(uint32_t id, const std::string& slow, bool loop)
    {
        animator::BlendTreeData tree;
        tree.type = animator::BlendTreeType::BlendTree1D;
        tree.parameterName = "speed";
        tree.entries.push_back(treeEntry(0x2001ull, slow, 0.0f, glm::vec2(0.0f)));
        tree.entries.push_back(treeEntry(0x2002ull, "run", 1.0f, glm::vec2(0.0f)));

        animator::AnimatorState state;
        state.id = id;
        state.name = "Tree";
        state.loop = loop;
        state.blendTree = tree;
        return state;
    }

    // The first state is the default. "speed" starts at 0.5.
    animator::AnimatorGraph graphOf(const std::vector<animator::AnimatorState>& states)
    {
        animator::AnimatorGraph graph;
        graph.parameters.push_back({"speed", animator::AnimatorParameterType::Float, 0.5f});
        graph.states = states;
        graph.defaultStateId = states.front().id;
        graph.nextStateId = static_cast<uint32_t>(states.size()) + 1u;
        return graph;
    }

    void addExit(animator::AnimatorGraph& graph, float exitTime, float blendDuration)
    {
        animator::AnimatorTransition transition;
        transition.id = 1;
        transition.sourceStateId = 1;
        transition.targetStateId = 2;
        transition.hasExitTime = true;
        transition.exitTime = exitTime;
        transition.blendDuration = blendDuration;
        graph.transitions.push_back(transition);
    }

    struct Rig
    {
        ClipLibrary clips;
        resource::AnimationData still = makeMovingClip("still", glm::vec3(0.0f), 0.0f, 24.0f); // a pose, no length
        resource::SkeletonData skeleton = makeSkeleton();

        animation::AnimationLoadCallback loader() const
        {
            return [this](const std::string& path) { return path == "still" ? &still : clips.find(path); };
        }

        std::unique_ptr<AnimatorStateMachine> machine(const animator::AnimatorGraph& graph) const
        {
            auto sm = std::make_unique<AnimatorStateMachine>();
            sm->initializeFromGraph(graph, &skeleton, loader());
            sm->setRootMotionEnabled(true);
            return sm;
        }

        std::unique_ptr<AnimationLayerStack> stack(const animator::AnimatorData& data) const
        {
            auto layers = std::make_unique<AnimationLayerStack>();
            layers->initialize(data, &skeleton, loader());
            return layers;
        }
    };

    glm::vec3 step(AnimatorStateMachine& sm, float deltaTime)
    {
        sm.update(deltaTime);
        return sm.consumeRootMotionDelta();
    }

    int countFired(const AnimatorStateMachine& sm, const std::string& name)
    {
        int count = 0;
        for (const std::string& fired : firedNames(sm))
            count += fired == name ? 1 : 0;
        return count;
    }

    glm::vec3 shownRoot(const std::vector<glm::mat4>& palette)
    {
        REQUIRE(palette.size() == 1u);
        return glm::vec3(palette[0][3]);
    }

    // Walk under one overlay that plays strafe as a direct clip.
    animator::AnimatorData withStrafe(bool loop, const std::string& maskName)
    {
        animator::AnimatorData data;
        animator::AnimationLayerData base;
        base.graph = graphOf({clipState(1, "Walk", "walk", true)});
        data.layers.push_back(base);

        animator::AnimationLayerData overlay;
        overlay.name = "Overlay";
        overlay.sourceMode = animator::LayerSourceMode::DirectClip;
        overlay.directClipRef = clipRef(0x3001ull, "strafe");
        overlay.directClipLoop = loop;
        overlay.boneMaskName = maskName;
        data.layers.push_back(overlay);
        return data;
    }
}

TEST_SUITE("Animation playhead")
{
    TEST_CASE("VK-1879 the clock rules")
    {
        using namespace animation;
        CHECK(wrapClipTicks(0.0f, 24.0f) == 0.0f);
        CHECK(wrapClipTicks(24.0f, 24.0f) == 24.0f); // the last key, not frame 0
        CHECK(wrapClipTicks(24.0001f, 24.0f) == 24.0f); // rounding of a held end
        CHECK(wrapClipTicks(30.0f, 24.0f) == doctest::Approx(6.0f));
        CHECK(wrapClipTicks(5.0f, 0.0f) == 5.0f);

        CHECK(normalizedPlayhead(1.2f, 1.2f) == 1.0f);
        CHECK(normalizedPlayhead(3.0f, 2.0f) == doctest::Approx(0.5f));
        CHECK(normalizedPlayhead(3.0f, 0.0f) == 0.0f);

        float time = 2.5f;
        CHECK(foldPlayhead(time, 1.0f, true) == 2u);
        CHECK(time == doctest::Approx(0.5f));
        time = 1.0f;
        CHECK(foldPlayhead(time, 1.0f, true) == 1u);
        CHECK(time == 0.0f);
        time = 2.5f;
        CHECK(foldPlayhead(time, 1.0f, false) == 0u);
        CHECK(time == 1.0f);
        time = 0.4f;
        CHECK(foldPlayhead(time, 1.0f, true) == 0u);
        CHECK(time == 0.4f);
        time = 0.4f;
        CHECK(foldPlayhead(time, 0.0f, true) == 0u); // no length: the time runs on
        CHECK(time == 0.4f);
    }

    TEST_CASE("VK-1869 a looping walk covers its whole distance at any frame rate")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = graphOf({clipState(1, "Walk", "walk", true)});
        struct Rate
        {
            float deltaTime;
            int frames;
        };
        // Each covers 3.5 s: 3.5 loops of 2 units. The last step is longer than the clip.
        for (const Rate& rate : {Rate{1.0f / 30.0f, 105}, Rate{1.0f / 60.0f, 210}, Rate{1.0f / 144.0f, 504},
                                 Rate{0.7f, 5}, Rate{1.75f, 2}})
        {
            CAPTURE(rate.deltaTime);
            const auto sm = rig.machine(graph);
            glm::vec3 total(0.0f);
            for (int i = 0; i < rate.frames; ++i)
            {
                const glm::vec3 delta = step(*sm, rate.deltaTime);
                CHECK_MESSAGE(closeTo(delta, glm::vec3(2.0f * rate.deltaTime, 0.0f, 0.0f), 1e-4f),
                              "frame " << i << ": " << describe(delta));
                total += delta;
            }
            CHECK_MESSAGE(closeTo(total, glm::vec3(7.0f, 0.0f, 0.0f), kSum), describe(total));
        }
    }

    TEST_CASE("VK-1869 a looping blend tree covers its whole distance")
    {
        // Half walk, half run: a cycle is 0.9 s and moves (1, 0, 2). 18 frames of 0.1 s are two cycles.
        const Rig rig;
        const animator::AnimatorGraph graph = graphOf({treeState(1, "walk", true)});
        const auto sm = rig.machine(graph);
        glm::vec3 total(0.0f);
        for (int i = 0; i < 18; ++i)
            total += step(*sm, 0.1f);
        CHECK_MESSAGE(closeTo(total, glm::vec3(2.0f, 0.0f, 4.0f), kSum), describe(total));
    }

    TEST_CASE("VK-1869 an instant transition keeps the frame's motion and does not jump back")
    {
        const Rig rig;
        animator::AnimatorGraph graph = graphOf({clipState(1, "Walk", "walk", true), clipState(2, "Idle", "idle", true)});
        addExit(graph, 0.45f, 0.0f);
        const auto sm = rig.machine(graph);

        // Walk leaves in the fifth frame (0.4 to 0.5), which still moves as walk.
        for (int i = 0; i < 5; ++i)
        {
            const glm::vec3 delta = step(*sm, 0.1f);
            CHECK_MESSAGE(closeTo(delta, glm::vec3(0.2f, 0.0f, 0.0f), 1e-4f), "frame " << i << ": " << describe(delta));
        }
        REQUIRE(sm->getMachineState().currentStateId == 2u);
        // Then idle: 0.1 units in 1.5 s.
        const glm::vec3 delta = step(*sm, 0.1f);
        CHECK_MESSAGE(closeTo(delta, glm::vec3(0.0f, 0.0f, 0.1f * 0.1f / 1.5f), 1e-4f), describe(delta));
    }

    TEST_CASE("VK-1869 a cross-fade blends the two motions, also while a clip wraps")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = makeTwinGraph(false, 0.0f);
        const auto sm = rig.machine(graph);
        for (int i = 0; i < 9; ++i)
            step(*sm, 0.1f);
        sm->forceTransitionTo(2u, 0.5f);

        // Walk goes on from 0.9 to 1.0 and wraps: (0.2, 0, 0) per frame. Run moves (0, 0.075, 0.5) per frame while its
        // bob rises. The weight grows by 0.2 per frame.
        const glm::vec3 first = step(*sm, 0.1f);
        CHECK_MESSAGE(closeTo(first, glm::vec3(0.16f, 0.015f, 0.1f), 1e-4f), describe(first));
        const glm::vec3 second = step(*sm, 0.1f);
        CHECK_MESSAGE(closeTo(second, glm::vec3(0.12f, 0.03f, 0.2f), 1e-4f), describe(second));
    }

    TEST_CASE("VK-1869 a changing blend-tree weight never moves the root backward")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = makeTwinGraph(true, 0.0f); // Run is a tree of walk and run
        const auto sm = rig.machine(graph);
        for (int i = 0; i < 9; ++i)
            step(*sm, 0.1f);
        sm->forceTransitionTo(2u, 0.5f);
        for (int i = 0; i < 60; ++i)
        {
            sm->setFloat("speed", i % 2 == 0 ? 1.0f : 0.1f);
            const glm::vec3 delta = step(*sm, 0.1f);
            const bool forward = delta.x >= -1e-5f && delta.z >= -1e-5f;
            CHECK_MESSAGE(forward, "frame " << i << ": " << describe(delta));
        }
    }

    TEST_CASE("VK-1871 a restored or reset machine fires only what it crosses")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = makeTwinGraph(false, 0.0f); // Walk: events at 0.25, 0.6 and 0.75
        const auto source = rig.machine(graph);
        for (int i = 0; i < 33; ++i)
            step(*source, 0.1f);
        REQUIRE(source->getMachineState().currentLoopCount == 3u);
        REQUIRE(source->getMachineState().stateTime == doctest::Approx(0.3f).epsilon(0.001));

        const auto restored = rig.machine(graph);
        restored->setMachineState(source->getMachineState());
        const glm::vec3 delta = step(*restored, 0.01f);
        CHECK(restored->getFiredEvents().empty());
        CHECK_MESSAGE(closeTo(delta, glm::vec3(0.02f, 0.0f, 0.0f), 1e-4f), describe(delta)); // no jump either

        source->reset();
        step(*source, 0.01f);
        CHECK(source->getFiredEvents().empty());
    }

    TEST_CASE("VK-1871 a stack restored from a snapshot continues in its loop")
    {
        const Rig rig;
        animator::AnimatorData data;
        data.graph = makeTwinGraph(false, 0.0f);
        const auto source = rig.stack(data);
        source->setRootMotionEnabled(true);
        for (int i = 0; i < 33; ++i)
            source->update(0.1f);

        const auto restored = rig.stack(data);
        animation::RuntimeAnimatorSystem::restoreLayerStack(
            *restored, animation::RuntimeAnimatorSystem::captureLayerStack(*source, true));
        const animation::AnimatorStateMachineState& state = restored->getBaseStateMachine()->getMachineState();
        CHECK(state.currentLoopCount == 3u);
        CHECK(state.exitTimeEvaluatedAtLoop == 3u); // an exit time this loop already passed stays evaluated

        restored->update(0.01f);
        CHECK(restored->getFiredEvents().empty());
        const glm::vec3 delta = restored->consumeRootMotionDelta();
        CHECK_MESSAGE(closeTo(delta, glm::vec3(0.02f, 0.0f, 0.0f), 1e-4f), describe(delta));
    }

    TEST_CASE("VK-1871 a restored time past the end is brought back into the clip")
    {
        const Rig rig;
        animation::AnimatorStateMachineState late;
        late.currentStateId = 1;
        late.stateTime = 3.3f;

        const animator::AnimatorGraph looping = graphOf({clipState(1, "Walk", "walk", true)});
        const auto loop = rig.machine(looping);
        loop->setMachineState(late);
        CHECK(loop->getMachineState().stateTime == doctest::Approx(0.3f).epsilon(0.001));

        const animator::AnimatorGraph oneShot = graphOf({clipState(1, "Walk", "walk", false)});
        const auto once = rig.machine(oneShot);
        once->setMachineState(late);
        CHECK(once->getMachineState().stateTime == doctest::Approx(1.0f));

        // The direct clip of a layer: strafe lasts 1.2 s, and 10 s are 8 loops and 0.4 s.
        for (const bool loops : {true, false})
        {
            CAPTURE(loops);
            const animator::AnimatorData data = withStrafe(loops, "");
            const auto stack = rig.stack(data);
            stack->restoreLayerState(1, {}, 10.0f, true, 1.0f);
            CHECK(stack->getLayers()[1].clipTime == doctest::Approx(loops ? 0.4f : 1.2f).epsilon(0.001));
        }
    }

    TEST_CASE("VK-1872 an event crossed in the frame of an exit fires once, for the state that was left")
    {
        const Rig rig;
        for (const float blendDuration : {0.0f, 0.25f})
        {
            CAPTURE(blendDuration);
            animator::AnimatorState swing = clipState(1, "Swing", "strafe", false);
            swing.events = {{"Hit", 0.98f, ""}};
            animator::AnimatorData data;
            data.graph = graphOf({swing, clipState(2, "Rest", "idle", true)});
            addExit(data.graph, 0.98f, blendDuration);
            const auto stack = rig.stack(data);

            int hits = 0;
            for (int i = 0; i < 30; ++i)
            {
                stack->update(0.1f);
                for (const animation::FiredLayerEvent& fired : stack->getFiredEvents())
                {
                    REQUIRE(fired.event != nullptr);
                    REQUIRE(fired.state != nullptr);
                    ++hits;
                    CHECK(fired.event->name == "Hit");
                    CHECK(fired.state->name == "Swing");
                    CHECK(stack->getCurrentStateName() == "Rest"); // the transition started in the same frame
                }
            }
            CHECK(hits == 1);
        }
    }

    TEST_CASE("VK-1872 events at 0 fire on entry and once per loop, and a long step fires each event once")
    {
        const Rig rig;
        animator::AnimatorState walk = clipState(1, "Walk", "walk", true);
        walk.events = {{"Start", 0.0f, ""}, {"Middle", 0.5f, ""}};
        const animator::AnimatorGraph graph = graphOf({walk});

        const auto sm = rig.machine(graph);
        int starts = 0;
        for (int i = 0; i < 25; ++i) // 2.5 loops
        {
            step(*sm, 0.1f);
            starts += countFired(*sm, "Start");
        }
        CHECK(starts == 3);

        const auto slow = rig.machine(graph);
        step(*slow, 2.5f);
        CHECK(countFired(*slow, "Start") == 1);
        CHECK(countFired(*slow, "Middle") == 1);
        CHECK(slow->getMachineState().currentLoopCount == 2u);
    }

    TEST_CASE("VK-1875 a blend tree's cycle is its clips' weighted length, and its phase survives a parameter change")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = graphOf({treeState(1, "walk", true)});
        const auto sm = rig.machine(graph);
        CHECK(sm->getCurrentStateDuration() == doctest::Approx(0.9f)); // half of 1 s, half of 0.8 s

        step(*sm, 0.45f);
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.5f));
        CHECK(sm->getStateTimeSeconds() == doctest::Approx(0.45f));

        sm->setFloat("speed", 1.0f);
        step(*sm, 0.0f);
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.5f));
        CHECK(sm->getCurrentStateDuration() == doctest::Approx(0.8f));
        step(*sm, 0.2f); // a quarter of run
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.75f));
        step(*sm, 0.3f); // the end of run and 0.1 s more
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.125f));
        CHECK(sm->getMachineState().currentLoopCount == 1u);
    }

    TEST_CASE("VK-1875 a still pose in a blend tree does not change the speed of the others")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = graphOf({treeState(1, "still", true)});
        const auto sm = rig.machine(graph);
        CHECK(sm->getCurrentStateDuration() == doctest::Approx(0.8f)); // speed 0.5: run alone sets the length
        step(*sm, 0.4f);
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.5f));

        // Only the still pose: nothing to advance, and the phase waits.
        sm->setFloat("speed", 0.0f);
        CHECK(sm->getCurrentStateDuration() == 0.0f);
        step(*sm, 0.4f);
        CHECK(sm->getNormalizedStateTime() == doctest::Approx(0.5f));
    }

    TEST_CASE("VK-1879 a one-shot holds its last key and fires its last event once")
    {
        const Rig rig;
        for (const bool isTree : {false, true})
        {
            CAPTURE(isTree);
            animator::AnimatorState once = isTree ? treeState(1, "walk", false) : clipState(1, "Walk", "walk", false);
            once.events = {{"End", 1.0f, ""}};
            const animator::AnimatorGraph graph = graphOf({once});
            const auto sm = rig.machine(graph);
            sm->setRootMotionEnabled(false); // the palette then shows the root
            const glm::vec3 lastKey = isTree ? glm::vec3(1.0f, 0.0f, 2.0f) : glm::vec3(2.0f, 0.0f, 0.0f);

            int ends = 0;
            for (int i = 0; i < 8; ++i)
            {
                sm->update(0.3f);
                ends += countFired(*sm, "End");
            }
            CHECK(ends == 1);
            CHECK(sm->getNormalizedStateTime() == 1.0f);
            CHECK(sm->getMachineState().currentLoopCount == 0u);
            const glm::vec3 shown = shownRoot(sm->getBoneMatrices());
            CHECK_MESSAGE(closeTo(shown, lastKey, 1e-4f), describe(shown));
        }

        const animator::AnimatorData data = withStrafe(false, "");
        const auto stack = rig.stack(data);
        for (int i = 0; i < 8; ++i)
            stack->update(0.3f);
        const glm::vec3 shown = shownRoot(stack->getBoneMatrices());
        CHECK_MESSAGE(closeTo(shown, glm::vec3(-1.5f, 0.0f, 0.0f), 1e-4f), describe(shown));
    }

    TEST_CASE("VK-1879 an exit time of 1 on a one-shot is reached")
    {
        const Rig rig;
        for (const bool isTree : {false, true})
        {
            CAPTURE(isTree);
            const animator::AnimatorState once = isTree ? treeState(1, "walk", false) : clipState(1, "Walk", "walk", false);
            animator::AnimatorGraph graph = graphOf({once, clipState(2, "Idle", "idle", true)});
            addExit(graph, 1.0f, 0.0f);
            const auto sm = rig.machine(graph);
            step(*sm, 0.7f);
            CHECK(sm->getMachineState().currentStateId == 1u);
            step(*sm, 0.7f);
            CHECK(sm->getMachineState().currentStateId == 2u);
        }
    }

    TEST_CASE("VK-1879 a one-shot advanced without a pose matches update()")
    {
        const Rig rig;
        for (const bool isTree : {false, true})
        {
            CAPTURE(isTree);
            animator::AnimatorState once = isTree ? treeState(1, "walk", false) : clipState(1, "Walk", "walk", false);
            once.events = {{"Start", 0.0f, ""}, {"End", 1.0f, ""}};
            const animator::AnimatorGraph graph = graphOf({once});
            const auto full = rig.machine(graph);
            const auto sampled = rig.machine(graph);

            glm::vec3 total(0.0f);
            for (int frame = 0; frame < 20; ++frame)
            {
                full->update(0.1f);
                sampled->advanceWithoutPose(0.1f);
                const std::string diff = machineStateDiff(full->getMachineState(), sampled->getMachineState());
                CHECK_MESSAGE(diff.empty(), "frame " << frame << ": " << diff);
                const bool sameFired = firedNames(*full) == firedNames(*sampled);
                CHECK_MESSAGE(sameFired, "frame " << frame << ": fired events differ");
                const glm::vec3 fullDelta = full->consumeRootMotionDelta();
                const glm::vec3 sampledDelta = sampled->consumeRootMotionDelta();
                CHECK_MESSAGE(closeTo(fullDelta, sampledDelta),
                              "frame " << frame << ": " << describe(fullDelta) << " vs " << describe(sampledDelta));
                total += fullDelta;
            }
            // One play, and nothing after its end.
            CHECK_MESSAGE(closeTo(total, isTree ? glm::vec3(1.0f, 0.0f, 2.0f) : glm::vec3(2.0f, 0.0f, 0.0f), kSum),
                          describe(total));
        }
    }

    TEST_CASE("VK-1894 forceTransitionTo restarts a state it finds and reports one it does not")
    {
        const Rig rig;
        const animator::AnimatorGraph graph = graphOf({clipState(1, "Idle", "idle", true),
                                                       clipState(2, "Walk", "walk", true),
                                                       clipState(3, "Swing", "walk", false)});
        const auto sm = rig.machine(graph);

        CHECK_FALSE(sm->forceTransitionTo("Jump", 0.0f));
        CHECK_FALSE(sm->forceTransitionTo(9u, 0.0f));
        CHECK(sm->getMachineState().currentStateId == 1u);

        // A loop never reads 1: its count of wraps tells that it has played once.
        CHECK(sm->forceTransitionTo("Walk", 0.0f));
        for (int i = 0; i < 12; ++i)
        {
            step(*sm, 0.1f);
            CHECK(sm->getNormalizedStateTime() < 1.0f);
        }
        CHECK(sm->getMachineState().currentLoopCount == 1u);
        CHECK(sm->forceTransitionTo("Walk", 0.0f));
        CHECK(sm->getMachineState().currentLoopCount == 0u);
        CHECK(sm->getNormalizedStateTime() == 0.0f);

        // A one-shot holds at exactly 1 until it is started again.
        CHECK(sm->forceTransitionTo(3u, 0.0f));
        for (int i = 0; i < 12; ++i)
            step(*sm, 0.1f);
        CHECK(sm->getNormalizedStateTime() == 1.0f);
        CHECK(sm->getMachineState().currentLoopCount == 0u);
        CHECK(sm->forceTransitionTo("Swing", 0.0f));
        CHECK(sm->getNormalizedStateTime() == 0.0f);
    }

    TEST_CASE("VK-1894 a layer stack reports a missing base state")
    {
        const Rig rig;
        animator::AnimatorData data;
        data.graph = makeTwinGraph(false, 0.0f);
        const auto stack = rig.stack(data);
        const uint32_t before = stack->getBaseStateMachine()->getMachineState().currentStateId;
        CHECK_FALSE(stack->forceTransitionTo("Jump", 0.0f));
        CHECK(stack->getBaseStateMachine()->getMachineState().currentStateId == before);
        CHECK(stack->forceTransitionTo("Run", 0.0f));
        CHECK(stack->getBaseStateMachine()->getMachineState().currentStateId != before);
    }

    TEST_CASE("VK-1878 a mask that matches no bone, or does not exist, selects no bone")
    {
        const Rig rig;
        // After 0.5 s the root is at x 1 in walk and at 0.5 / 1.2 * -1.5 = -0.625 in the overlay's strafe.
        const auto shownX = [&rig](const std::string& maskName)
        {
            animator::AnimatorData data = withStrafe(true, maskName);
            animator::BoneMaskDefinition root;
            root.name = "Upper";
            root.includedBoneNames = {"Root"};
            data.boneMasks.push_back(root);
            animator::BoneMaskDefinition other;
            other.name = "Tail";
            other.includedBoneNames = {"NoSuchBone"};
            data.boneMasks.push_back(other);

            const auto stack = rig.stack(data);
            stack->update(0.5f);
            return shownRoot(stack->getBoneMatrices()).x;
        };
        CHECK(shownX("") == doctest::Approx(-0.625f)); // no mask: every bone
        CHECK(shownX("Upper") == doctest::Approx(-0.625f));
        CHECK(shownX("Tail") == doctest::Approx(1.0f));
        CHECK(shownX("Unknown") == doctest::Approx(1.0f));
    }

    TEST_CASE("VK-1878 a masked layer on a skeleton with more bones than a mask holds")
    {
        const glm::mat4 moved = glm::translate(glm::mat4(1.0f), glm::vec3(3.0f, 0.0f, 0.0f));
        const std::vector<glm::mat4> rest(300, glm::mat4(1.0f));
        const std::vector<glm::mat4> layer(300, moved);
        animator::BoneMask mask;
        mask.set(255);

        // std::bitset::test throws past the last bit.
        std::vector<glm::mat4> replaced = rest;
        animation::AnimationBlender::blendPosesWithMask(replaced, layer, 1.0f, mask, true);
        CHECK(replaced[255][3].x == doctest::Approx(3.0f));
        CHECK(replaced[254][3].x == 0.0f);
        CHECK(replaced[299][3].x == 0.0f);

        std::vector<glm::mat4> added = rest;
        animation::AnimationBlender::additivePoseBlend(added, layer, 1.0f, mask, true, rest);
        CHECK(added[255][3].x == doctest::Approx(3.0f));
        CHECK(added[254][3].x == 0.0f);
        CHECK(added[299][3].x == 0.0f);
    }
}
