#include <doctest.h>

#include <animation/AnimationLOD.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimatorStateMachine.hpp>
#include <animator/AnimatorTypes.hpp>

#include <glm/glm.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1850: an animator advanced only on the frames its LOD evaluated a pose, by one frame's delta, so LOD1 played at
// half speed and LOD2 at a sixth; LOD3 and off-screen animators stood still. Events, transitions and root motion
// therefore depended on the camera. Now every playing animator advances every frame and AnimationLODManager::planStep()
// only decides about its pose. RuntimeAnimatorSystem itself needs the registry and the job system, so its wiring is
// pinned as source text; ThrottledStack below does for one animator what it does for each.

namespace
{
    using namespace animation_fixtures;
    using animation::AnimationLODLevel;
    using animation::AnimationLODStep;

    // The default thresholds are 25, 75 and 150 m.
    constexpr float kNear = 10.0f * 10.0f;
    constexpr float kLod1 = 50.0f * 50.0f;
    constexpr float kLod2 = 100.0f * 100.0f;
    constexpr float kLod3 = 200.0f * 200.0f;

    animator::AnimatorData makeData(animator::AnimatorGraph graph)
    {
        animator::AnimatorData data;
        data.name = "lod";
        data.graph = std::move(graph);
        return data;
    }

    // One looping 10 s clip whose root walks 100 units: a displayed palette's x tells which time it shows.
    animator::AnimatorGraph makeLongGraph()
    {
        animator::AnimatorGraph graph;
        animator::AnimatorState walk;
        walk.id = 1;
        walk.name = "Walk";
        walk.animationRef = clipRef(0xF1ull, "long");
        walk.loop = true;
        graph.states.push_back(walk);
        graph.defaultStateId = 1;
        graph.nextStateId = 2;
        return graph;
    }

    struct ThrottledStack
    {
        animation::AnimationLODManager manager;
        animation::EntityAnimationLODState lod;
        animation::AnimationLayerStack stack;

        AnimationLODStep step(float distanceSquared, bool visible, bool pin = false)
        {
            const AnimationLODStep planned = manager.planStep(lod, distanceSquared, visible, pin);
            if (planned == AnimationLODStep::Evaluate)
            {
                stack.update(kFrame);
                if (lod.currentLOD == AnimationLODLevel::LOD1)
                    manager.cacheEvaluatedPose(lod, stack.getMutableBoneMatrices());
                return planned;
            }

            stack.advanceWithoutPose(kFrame);
            if (planned == AnimationLODStep::Interpolate)
            {
                const uint32_t interval = manager.getConfig().updateIntervals[1];
                manager.interpolateCachedPoses(lod, static_cast<float>(lod.framesSinceLastEval) / static_cast<float>(interval),
                                               stack.getMutableBoneMatrices());
            }
            return planned;
        }

        float shownX() const { return stack.getBoneMatrices().at(0)[3].x; }
    };

    std::vector<std::string> stackEvents(const animation::AnimationLayerStack& stack)
    {
        std::vector<std::string> out;
        for (const animation::FiredLayerEvent& fired : stack.getFiredEvents())
            out.push_back(fired.event ? fired.event->name : "");
        return out;
    }

    // A stack posed every frame against one throttled at this distance: same playhead, events and root motion on
    // every frame, through loops, a blend into Run and the "back" trigger.
    void checkThrottledAdvances(float distanceSquared, bool visible, bool runIsBlendTree)
    {
        const auto skeleton = makeSkeleton();
        const ClipLibrary clips;
        const animator::AnimatorData data = makeData(makeTwinGraph(runIsBlendTree, 0.2f));

        animation::AnimationLayerStack full;
        full.initialize(data, &skeleton, clips.loader());
        ThrottledStack throttled;
        throttled.stack.initialize(data, &skeleton, clips.loader());
        REQUIRE(full.isInitialized());
        REQUIRE(throttled.stack.isInitialized());
        full.setRootMotionEnabled(true);
        throttled.stack.setRootMotionEnabled(true);

        int fired = 0;
        bool sawBlend = false, sawRun = false, sawLoop = false, sawMotion = false, sawBack = false;
        for (int frame = 0; frame < 320; ++frame)
        {
            if (frame == 80)
            {
                full.setBool("go", true);
                throttled.stack.setBool("go", true);
            }
            if (frame == 200)
            {
                full.setTrigger("back");
                throttled.stack.setTrigger("back");
            }

            const uint32_t stateBefore = full.getBaseStateMachine()->getMachineState().currentStateId;
            full.update(kFrame);
            throttled.step(distanceSquared, visible);

            const auto& state = full.getBaseStateMachine()->getMachineState();
            const std::string diff =
                machineStateDiff(state, throttled.stack.getBaseStateMachine()->getMachineState());
            CHECK_MESSAGE(diff.empty(), "frame " << frame << ": " << diff);

            const std::vector<std::string> events = stackEvents(full);
            const bool sameEvents = events == stackEvents(throttled.stack);
            CHECK_MESSAGE(sameEvents, "frame " << frame << ": fired events differ");
            fired += static_cast<int>(events.size());

            const glm::vec3 delta = full.consumeRootMotionDelta();
            const glm::vec3 throttledDelta = throttled.stack.consumeRootMotionDelta();
            CHECK_MESSAGE(closeTo(delta, throttledDelta), "frame " << frame << ": root motion " << describe(delta)
                                                                   << " vs " << describe(throttledDelta));

            sawBlend = sawBlend || state.isBlending;
            sawRun = sawRun || state.currentStateId == 2u;
            sawBack = sawBack || (stateBefore == 2u && state.currentStateId == 1u);
            sawLoop = sawLoop || state.currentLoopCount > 0u;
            sawMotion = sawMotion || std::abs(delta.x) + std::abs(delta.z) > 1e-3f;
        }
        CHECK(fired > 0);
        CHECK(sawBlend);
        CHECK(sawRun);
        CHECK(sawBack);
        CHECK(sawLoop);
        CHECK(sawMotion);
    }
}

TEST_SUITE("AnimationLODAdvance")
{
    TEST_CASE("VK-1850 a throttled animator keeps the playhead, events and root motion of one posed every frame")
    {
        float distanceSquared = kNear;
        bool visible = true;
        SUBCASE("LOD0") {}
        SUBCASE("LOD1") { distanceSquared = kLod1; }
        SUBCASE("LOD2") { distanceSquared = kLod2; }
        SUBCASE("LOD3") { distanceSquared = kLod3; }
        SUBCASE("off screen") { visible = false; }

        for (bool runIsBlendTree : {false, true})
        {
            CAPTURE(runIsBlendTree);
            checkThrottledAdvances(distanceSquared, visible, runIsBlendTree);
        }
    }

    TEST_CASE("VK-1850 planStep evaluates at the level's interval")
    {
        const animation::AnimationLODManager manager;
        const auto evaluations = [&manager](float distanceSquared, bool pin)
        {
            animation::EntityAnimationLODState state;
            std::vector<int> frames;
            for (int frame = 0; frame < 13; ++frame)
            {
                if (manager.planStep(state, distanceSquared, true, pin) == AnimationLODStep::Evaluate)
                    frames.push_back(frame);
            }
            return frames;
        };

        CHECK(evaluations(kNear, false).size() == 13u);
        const bool lod1 = evaluations(kLod1, false) == std::vector<int>{0, 2, 4, 6, 8, 10, 12};
        const bool lod2 = evaluations(kLod2, false) == std::vector<int>{0, 6, 12};
        const bool lod3 = evaluations(kLod3, false) == std::vector<int>{0}; // posed once, then frozen
        CHECK(lod1);
        CHECK(lod2);
        CHECK(lod3);
        CHECK(evaluations(kLod3, true).size() == 13u); // VK-1410: pinned to LOD0
    }

    TEST_CASE("VK-1944 everything beyond the third distance is LOD3")
    {
        const animation::AnimationLODManager manager;
        CHECK(manager.computeLODLevel(149.0f * 149.0f) == AnimationLODLevel::LOD2);
        CHECK(manager.computeLODLevel(150.0f * 150.0f) == AnimationLODLevel::LOD3);
        CHECK(manager.computeLODLevel(301.0f * 301.0f) == AnimationLODLevel::LOD3);
        CHECK(manager.computeLODLevel(100000.0f * 100000.0f) == AnimationLODLevel::LOD3);
    }

    TEST_CASE("VK-1850 planStep poses an animator again when it comes into view or gets closer")
    {
        const animation::AnimationLODManager manager;
        animation::EntityAnimationLODState state;

        SUBCASE("off screen: never posed, then posed on the first visible frame, at any level")
        {
            for (float distanceSquared : {kNear, kLod1, kLod2, kLod3})
            {
                CAPTURE(distanceSquared);
                static_cast<void>(manager.planStep(state, distanceSquared, true, false));
                for (int i = 0; i < 10; ++i)
                    CHECK(manager.planStep(state, distanceSquared, false, false) == AnimationLODStep::AdvanceOnly);
                CHECK(manager.planStep(state, distanceSquared, true, false) == AnimationLODStep::Evaluate);
            }
        }
        SUBCASE("a finer level is posed at once")
        {
            CHECK(manager.planStep(state, kLod3, true, false) == AnimationLODStep::Evaluate);
            CHECK(manager.planStep(state, kLod3, true, false) == AnimationLODStep::AdvanceOnly);
            CHECK(manager.planStep(state, kLod2, true, false) == AnimationLODStep::Evaluate);
            CHECK(manager.planStep(state, kLod2, true, false) == AnimationLODStep::AdvanceOnly);
            CHECK(manager.planStep(state, kLod1, true, false) == AnimationLODStep::Evaluate);
        }
        SUBCASE("a coarser level keeps the finer pose until its own interval")
        {
            CHECK(manager.planStep(state, kNear, true, false) == AnimationLODStep::Evaluate);
            CHECK(manager.planStep(state, kLod3, true, false) == AnimationLODStep::AdvanceOnly);
            CHECK(state.currentLOD == AnimationLODLevel::LOD3);
        }
    }

    TEST_CASE("VK-1850 planStep interpolates only between two poses of the same uninterrupted LOD1 stretch")
    {
        const animation::AnimationLODManager manager;
        animation::EntityAnimationLODState state;
        const auto run = [&](float distanceSquared, bool visible)
        {
            const AnimationLODStep step = manager.planStep(state, distanceSquared, visible, false);
            if (step == AnimationLODStep::Evaluate && state.currentLOD == AnimationLODLevel::LOD1)
            {
                std::vector<glm::mat4> pose(1, glm::mat4(1.0f));
                manager.cacheEvaluatedPose(state, pose);
            }
            return step;
        };

        CHECK(run(kLod1, true) == AnimationLODStep::Evaluate);
        CHECK(run(kLod1, true) == AnimationLODStep::AdvanceOnly); // one pose so far
        CHECK(run(kLod1, true) == AnimationLODStep::Evaluate);
        CHECK(run(kLod1, true) == AnimationLODStep::Interpolate);

        SUBCASE("a cull drops both poses") { CHECK(run(kLod1, false) == AnimationLODStep::AdvanceOnly); }
        SUBCASE("a stay at LOD0 drops both poses") { CHECK(run(kNear, true) == AnimationLODStep::Evaluate); }
        SUBCASE("a stay at LOD2 drops both poses") { run(kLod2, true); }
        CHECK_FALSE(state.hasCachedPoseA);
        CHECK_FALSE(state.hasCachedPoseB);

        bool evaluated = false;
        for (int i = 0; i < 3 && !evaluated; ++i)
        {
            const AnimationLODStep step = run(kLod1, true);
            CHECK(step != AnimationLODStep::Interpolate);
            evaluated = step == AnimationLODStep::Evaluate;
        }
        CHECK(evaluated);
        CHECK(run(kLod1, true) == AnimationLODStep::AdvanceOnly); // again only one pose
    }

    TEST_CASE("VK-1850 the pose shown at LOD1 never moves backward and lags at most one interval")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeMovingClip("long", glm::vec3(100.0f, 0.0f, 0.0f), 240.0f, 24.0f);
        const animator::AnimatorData data = makeData(makeLongGraph());
        ThrottledStack throttled;
        throttled.stack.initialize(data, &skeleton, [&clip](const std::string&) { return &clip; });
        REQUIRE(throttled.stack.isInitialized());

        constexpr float kPerFrame = 10.0f * kFrame; // 100 units in 10 s
        constexpr float kSlack = 1e-3f;
        float previous = -1.0f;
        bool interpolated = false;
        for (int frame = 1; frame <= 240; ++frame)
        {
            CAPTURE(frame);
            // LOD1, a stretch at LOD0, LOD1 again, off screen, LOD1 again.
            const bool visible = frame <= 120 || frame > 160;
            const float distanceSquared = frame > 60 && frame <= 90 ? kNear : kLod1;
            const AnimationLODStep step = throttled.step(distanceSquared, visible);
            interpolated = interpolated || step == AnimationLODStep::Interpolate;

            const float shown = throttled.shownX();
            const float current = static_cast<float>(frame) * kPerFrame;
            CHECK(shown >= previous - kSlack);
            CHECK(shown <= current + kSlack);
            if (visible)
                CHECK(shown >= current - 2.0f * kPerFrame - kSlack);
            previous = shown;
        }
        CHECK(interpolated);
    }

    TEST_CASE("VK-1850 RuntimeAnimatorSystem: events and root motion over every advanced stack, IK over the posed ones")
    {
        const std::string system = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystem.cpp");
        CHECK(system.find("for(auto&[entity,anim]:frame.advanced)applyRootMotion(entity,anim,registry);"
                          "for(auto&[entity,anim]:frame.posed)applyIKPostProcess(entity,anim,registry);") != std::string::npos);
        CHECK(system.find("animatorSources.erase(entity);entityLODStates.erase(entity);") != std::string::npos);
        CHECK(system.find("editPreviewDirty=true;entityLODStates.clear();}") != std::string::npos);

        const std::string eval = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp");
        CHECK(eval.find("if(!posedForPhysics&&!isEntityInFrustum(item.entity,registry)){++tlCulled[slot];"
                        "lodManager.planStep(lodState,0.0f,false,false);continue;}") != std::string::npos);
        // A stack is either evaluated or advanced without a pose, never both.
        CHECK(eval.find("if(r.step==AnimationLODStep::Evaluate){"
                        "evalCandidates.push_back({work[i].entity,work[i].anim});continue;}"
                        "advanceOnly.push_back({work[i].entity,work[i].anim});") != std::string::npos);
        CHECK(countOf(eval, "advanceOnly[i].second->advanceWithoutPose(deltaTime);") == 1u);
        CHECK(countOf(eval, "->update(") == 1u);
        CHECK(eval.find("frame.advanced=frame.posed;"
                        "frame.advanced.insert(frame.advanced.end(),advanceOnly.begin(),advanceOnly.end());") != std::string::npos);
        // The poses are cached before IK touches the palette.
        CHECK(eval.find("cachePosesAndInterpolate(frame.posed,lodInterpolateEntities);returnframe;") != std::string::npos);
    }
}
