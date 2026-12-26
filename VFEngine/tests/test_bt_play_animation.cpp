#include <doctest.h>
#include <behaviortree/BehaviorTreeRuntime.hpp>
#include <behaviortree/BehaviorTreeTypes.hpp>
#include <behaviortree/Blackboard.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1894: PlayAnimation used to force its state on every tick, so with waitForCompletion it held the first frame and
// never finished. The node now starts the state once per run and watches it, and a finished node runs again when Root,
// RepeatUntilFail or a Selector restarts it.

namespace
{
    namespace bt = behaviortree;
    using Status = bt::BTNodeStatus;
    using Type = bt::BTNodeType;

    constexpr float kFrame = 0.125f; // exact in binary, so the clips below end on a frame

    // An animator with the engine's playhead rules: a one-shot holds at its end, a loop wraps and counts.
    struct FakeAnimator : bt::IBTTaskExecutor
    {
        struct State
        {
            float seconds;
            bool loop;
        };
        const std::unordered_map<std::string, State> states{
            {"Idle", {1.0f, true}}, {"Attack", {0.5f, false}}, {"Walk", {0.25f, true}}, {"Pose", {0.0f, false}}};

        bool ready = true;
        bool pending = false;
        std::string current = "Idle";
        float time = 0.0f;
        uint32_t loops = 0;

        std::vector<std::string> starts;
        Status moveStatus = Status::Running;
        std::vector<bool> moveFirstTicks;
        Status queryStatus = Status::Running;
        std::vector<bool> queryFirstTicks;
        std::vector<uint32_t> aborts;

        void advance()
        {
            const State& state = states.at(current);
            if (!ready || state.seconds <= 0.0f)
                return;
            time += kFrame;
            if (time < state.seconds)
                return;
            time = state.loop ? time - state.seconds : state.seconds;
            loops += state.loop ? 1u : 0u;
        }

        bt::AnimationPlayback getAnimationPlayback(services::EntityHandle) override
        {
            bt::AnimationPlayback playback;
            playback.ready = ready;
            playback.pending = pending;
            if (!ready)
                return playback;
            const State& state = states.at(current);
            playback.stateName = current;
            playback.normalizedTime = state.seconds > 0.0f ? time / state.seconds : 0.0f;
            playback.durationSeconds = state.seconds;
            playback.loopCount = loops;
            return playback;
        }
        bool startAnimationState(services::EntityHandle, const std::string& stateName) override
        {
            if (!states.contains(stateName))
                return false;
            starts.push_back(stateName);
            current = stateName;
            time = 0.0f;
            loops = 0;
            return true;
        }

        Status executeMoveTo(services::EntityHandle, const bt::MoveToRequest&, bt::Blackboard&, bool isFirstTick) override
        {
            moveFirstTicks.push_back(isFirstTick);
            return moveStatus;
        }
        Status executeEnvironmentQuery(services::EntityHandle, const bt::BTNode&, const bt::EnvironmentQueryRequest&,
                                       bt::Blackboard&, bool isFirstTick) override
        {
            queryFirstTicks.push_back(isFirstTick);
            return queryStatus;
        }
        void onAbort(services::EntityHandle, const bt::BTNode& node) override { aborts.push_back(node.id); }
        Status executeScriptTask(services::EntityHandle, const std::string&, const std::string&, bt::Blackboard&,
                                 float) override
        {
            return Status::Success;
        }
        Status executeLog(const std::string&, bt::LogLevel) override { return Status::Success; }
        Status executeLineOfSight(services::EntityHandle, const std::string&, float, float, bt::Blackboard&) override
        {
            return Status::Success;
        }
    };

    struct Tree
    {
        bt::BehaviorTreeData data;
        bt::BehaviorTreeRuntime runtime;

        Tree()
        {
            data.graph.rootNodeId = 1;
            add(1, Type::Root, 0);
        }

        // Children run in the order they are added.
        bt::BTNode& add(uint32_t id, Type type, uint32_t parent)
        {
            bt::BTNode node;
            node.id = id;
            node.type = type;
            node.name = bt::nodeTypeToString(type);
            data.graph.nodes.push_back(node);
            data.graph.nextNodeId = id + 1;
            if (parent != 0)
            {
                bt::BTLink link;
                link.id = data.graph.nextLinkId++;
                link.sourceNodeId = parent;
                link.targetNodeId = id;
                link.sortOrder = link.id;
                data.graph.links.push_back(link);
            }
            return data.graph.nodes.back();
        }

        void addPlay(uint32_t id, uint32_t parent, const std::string& stateName, bool wait)
        {
            add(id, Type::PlayAnimation, parent).properties = {{"stateName", stateName}, {"waitForCompletion", wait}};
        }

        void start() { runtime.init(std::make_shared<bt::BehaviorTreeData>(data), services::EntityHandle{1}); }

        // One frame: the tree first, then the animator, as in the engine.
        Status frame(FakeAnimator& animator)
        {
            const Status status = runtime.tick(kFrame, &animator);
            animator.advance();
            return status;
        }

        std::vector<Status> frames(FakeAnimator& animator, int count)
        {
            std::vector<Status> statuses;
            for (int i = 0; i < count; ++i)
                statuses.push_back(frame(animator));
            return statuses;
        }
    };

    using Statuses = std::vector<Status>;
    constexpr Status R = Status::Running;
    constexpr Status S = Status::Success;
    constexpr Status F = Status::Failure;
}

TEST_SUITE("BTPlayAnimation")
{
    TEST_CASE("VK-1894 waitForCompletion starts the state once and succeeds at its end")
    {
        Tree tree;
        tree.addPlay(2, 1, "Attack", true);
        tree.start();
        FakeAnimator animator;

        const Statuses run = tree.frames(animator, 5);
        CHECK((run == Statuses{R, R, R, R, S}));
        CHECK((animator.starts == std::vector<std::string>{"Attack"}));

        // Root restarts the finished tree: the swing is played again.
        CHECK(tree.frame(animator) == R);
        CHECK(animator.starts.size() == 2);
    }

    TEST_CASE("VK-1894 waiting restarts a state that is already playing")
    {
        Tree tree;
        tree.addPlay(2, 1, "Attack", true);
        tree.start();
        FakeAnimator animator;
        animator.current = "Attack";
        animator.time = 0.375f;

        const Statuses run = tree.frames(animator, 5);
        CHECK((run == Statuses{R, R, R, R, S}));
        CHECK(animator.starts.size() == 1);
    }

    TEST_CASE("VK-1894 a loop, a state the animator leaves and a state without a clip all finish")
    {
        SUBCASE("a loop finishes after its first cycle")
        {
            Tree tree;
            tree.addPlay(2, 1, "Walk", true);
            tree.start();
            FakeAnimator animator;
            const Statuses run = tree.frames(animator, 3);
            CHECK((run == Statuses{R, R, S}));
            CHECK(animator.starts.size() == 1);
        }
        SUBCASE("a transition out of the state")
        {
            Tree tree;
            tree.addPlay(2, 1, "Attack", true);
            tree.start();
            FakeAnimator animator;
            tree.frames(animator, 2);
            animator.current = "Idle";
            animator.time = 0.0f;
            CHECK(tree.frame(animator) == S);
            CHECK(animator.starts.size() == 1);
        }
        SUBCASE("no clip")
        {
            Tree tree;
            tree.addPlay(2, 1, "Pose", true);
            tree.start();
            FakeAnimator animator;
            const Statuses run = tree.frames(animator, 2);
            CHECK((run == Statuses{R, S}));
        }
    }

    TEST_CASE("VK-1894 an unknown state or an entity without an animator fails")
    {
        for (const bool wait : {false, true})
        {
            CAPTURE(wait);
            Tree unknown;
            unknown.addPlay(2, 1, "Jump", wait);
            unknown.start();
            FakeAnimator animator;
            CHECK(unknown.frame(animator) == F);
            CHECK(animator.starts.empty());

            Tree tree;
            tree.addPlay(2, 1, "Attack", wait);
            tree.start();
            FakeAnimator none;
            none.ready = false;
            CHECK(tree.frame(none) == F);
            CHECK(none.starts.empty());
        }
    }

    TEST_CASE("VK-1894 an animator that is created after the first tick still gets its state")
    {
        for (const bool wait : {false, true})
        {
            CAPTURE(wait);
            Tree tree;
            tree.addPlay(2, 1, "Attack", wait);
            tree.start();
            FakeAnimator animator;
            animator.ready = false;
            animator.pending = true;
            CHECK(tree.frame(animator) == R);
            CHECK(animator.starts.empty());

            animator.ready = true;
            CHECK(tree.frame(animator) == (wait ? R : S));
            CHECK(animator.starts.size() == 1);
        }
    }

    TEST_CASE("VK-1894 an animator that never comes, or goes away, fails the node")
    {
        Tree tree;
        tree.addPlay(2, 1, "Attack", true);
        tree.start();
        FakeAnimator animator;
        animator.ready = false;
        animator.pending = true;
        const Statuses run = tree.frames(animator, 8); // 1 s
        CHECK((run == Statuses{R, R, R, R, R, R, R, F}));

        Tree cut;
        cut.addPlay(2, 1, "Attack", true);
        cut.start();
        FakeAnimator reloaded;
        CHECK(cut.frame(reloaded) == R);
        reloaded.ready = false;
        reloaded.pending = true;
        CHECK(cut.frame(reloaded) == F);
    }

    TEST_CASE("VK-1894 without waiting, a playing state is left alone and an ended one-shot is played again")
    {
        Tree idle;
        idle.addPlay(2, 1, "Idle", false);
        idle.start();
        FakeAnimator animator;
        const Statuses run = idle.frames(animator, 10);
        CHECK((run == Statuses(10, S)));
        CHECK(animator.starts.empty());
        CHECK(animator.loops == 1u); // it played on under the node

        Tree attack;
        attack.addPlay(2, 1, "Attack", false);
        attack.start();
        FakeAnimator fighter;
        attack.frames(fighter, 4);
        CHECK(fighter.starts.size() == 1);
        REQUIRE(fighter.time == 0.5f); // ended, held on its last frame
        attack.frame(fighter);
        CHECK(fighter.starts.size() == 2);
    }

    TEST_CASE("VK-1894 a node that was aborted starts the state again")
    {
        // Selector [ alert == true (LowerPriority) -> Wait, PlayAnimation ]
        Tree tree;
        tree.add(2, Type::Selector, 1);
        tree.add(3, Type::BlackboardCondition, 2).properties = {{"key", std::string("alert")},
                                                                {"compareOp", std::string("==")},
                                                                {"compareValue", true},
                                                                {"abortMode", std::string("LowerPriority")}};
        tree.add(4, Type::Wait, 3).properties = {{"duration", kFrame}};
        tree.addPlay(5, 2, "Attack", true);
        tree.start();
        FakeAnimator animator;

        tree.runtime.getBlackboard().set("alert", false);
        tree.frames(animator, 2);
        CHECK(animator.starts.size() == 1);

        tree.runtime.getBlackboard().set("alert", true);
        CHECK(tree.frame(animator) == S); // the Wait
        CHECK(animator.starts.size() == 1);

        tree.runtime.getBlackboard().set("alert", false);
        CHECK(tree.frame(animator) == R);
        CHECK(animator.starts.size() == 2);
    }

    TEST_CASE("VK-1894 the same state twice in a Sequence is played twice")
    {
        Tree tree;
        tree.add(2, Type::Sequence, 1);
        tree.addPlay(3, 2, "Attack", true);
        tree.addPlay(4, 2, "Attack", true);
        tree.start();
        FakeAnimator animator;
        const Statuses run = tree.frames(animator, 9);
        CHECK((run == Statuses{R, R, R, R, R, R, R, R, S}));
        CHECK(animator.starts.size() == 2);
    }

    TEST_CASE("VK-1894 a Parallel that goes on does not play a finished node again")
    {
        for (const bool wait : {false, true})
        {
            CAPTURE(wait);
            Tree tree;
            tree.add(2, Type::Parallel, 1).properties = {{"policy", std::string("RequireAll")}};
            tree.addPlay(3, 2, "Attack", wait);
            tree.add(4, Type::MoveTo, 2);
            tree.start();
            FakeAnimator animator;
            const Statuses run = tree.frames(animator, 8);
            CHECK((run == Statuses(8, R)));
            CHECK(animator.starts.size() == 1);

            animator.moveStatus = S;
            CHECK(tree.frame(animator) == S);
            CHECK(animator.starts.size() == 1);
            tree.frame(animator); // a new run of the tree
            CHECK(animator.starts.size() == 2);
        }
    }

    TEST_CASE("VK-1894 RepeatUntilFail plays its child again after a success")
    {
        Tree tree;
        tree.add(2, Type::RepeatUntilFail, 1);
        tree.addPlay(3, 2, "Attack", true);
        tree.start();
        FakeAnimator animator;
        tree.frames(animator, 5);
        CHECK(animator.starts.size() == 1);
        CHECK(tree.frame(animator) == R);
        CHECK(animator.starts.size() == 2);
    }

    TEST_CASE("a Selector that goes back into a guarded branch starts a new run of it")
    {
        // The guard holds all the time, so the branch pre-empts the MoveTo on every tick.
        Tree tree;
        tree.add(2, Type::Selector, 1);
        tree.add(3, Type::BlackboardCondition, 2).properties = {{"key", std::string("alert")},
                                                                {"compareOp", std::string("==")},
                                                                {"compareValue", true},
                                                                {"abortMode", std::string("LowerPriority")}};
        tree.add(4, Type::EnvironmentQuery, 3);
        tree.add(5, Type::EnvironmentQuery, 2); // a failed branch between the guard and the running one
        tree.add(6, Type::MoveTo, 2);
        tree.start();
        tree.runtime.getBlackboard().set("alert", true);
        FakeAnimator animator;
        animator.queryStatus = F;

        const Statuses run = tree.frames(animator, 2);
        CHECK((run == Statuses{R, R}));
        CHECK((animator.queryFirstTicks == std::vector<bool>{true, true, true, true}));
        CHECK((animator.aborts == std::vector<uint32_t>{6}));
    }

    TEST_CASE("VK-1894 Cooldown starts a new run of its child once the cooldown is over")
    {
        Tree tree;
        tree.add(2, Type::Selector, 1);
        tree.add(3, Type::BlackboardCondition, 2).properties = {{"key", std::string("alert")},
                                                                {"compareOp", std::string("==")},
                                                                {"compareValue", true},
                                                                {"abortMode", std::string("LowerPriority")}};
        tree.add(4, Type::Cooldown, 3).properties = {{"cooldownTime", 2.0f * kFrame}};
        tree.add(5, Type::EnvironmentQuery, 4);
        tree.add(6, Type::MoveTo, 2);
        tree.start();
        tree.runtime.getBlackboard().set("alert", true);
        FakeAnimator animator;
        animator.queryStatus = F;

        const Statuses run = tree.frames(animator, 2); // the query fails, then the Cooldown cools down
        CHECK((run == Statuses{R, R}));
        CHECK((animator.queryFirstTicks == std::vector<bool>{true}));
        tree.frame(animator);
        CHECK((animator.queryFirstTicks == std::vector<bool>{true, true}));
    }

    TEST_CASE("VK-1894 Root restarts a finished query, and only then is it a first tick")
    {
        Tree tree;
        tree.add(2, Type::EnvironmentQuery, 1);
        tree.start();
        FakeAnimator animator;
        tree.frames(animator, 2);
        animator.queryStatus = S;
        tree.frames(animator, 2);
        CHECK((animator.queryFirstTicks == std::vector<bool>{true, false, false, true}));
    }

    TEST_CASE("a Parallel that finishes on every tick aborts its siblings and starts them anew every time")
    {
        // LineOfSight succeeds on every tick, so the tree finishes on every tick and the Wait never gets anywhere.
        Tree tree;
        tree.add(2, Type::Parallel, 1).properties = {{"policy", std::string("RequireOne")}};
        tree.add(3, Type::LineOfSight, 2);
        tree.add(4, Type::Sequence, 2);
        tree.add(5, Type::Wait, 4).properties = {{"duration", 4.0f * kFrame}};
        tree.addPlay(6, 4, "Attack", false);
        tree.add(7, Type::MoveTo, 2);
        tree.add(8, Type::EnvironmentQuery, 2);
        tree.start();
        FakeAnimator animator;

        const Statuses run = tree.frames(animator, 2);
        CHECK((run == Statuses(2, S)));
        CHECK((animator.aborts == std::vector<uint32_t>{5, 7, 8, 5, 7, 8}));
        CHECK((animator.moveFirstTicks == std::vector<bool>{true, true}));
        CHECK((animator.queryFirstTicks == std::vector<bool>{true, true}));
        tree.frames(animator, 3);
        CHECK(animator.starts.empty());
    }

    TEST_CASE("VK-1894 the engine's executor reads the playback without touching the animator")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string source = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine" / "core" / "adapters" / "ai" / "BehaviorTreeAdapter.cpp"));
        const size_t read = source.find("BehaviorTreeAdapter::getAnimationPlayback(");
        const size_t start = source.find("BehaviorTreeAdapter::startAnimationState(");
        const size_t next = source.find("BehaviorTreeAdapter::executeScriptTask(");
        REQUIRE(read != std::string::npos);
        REQUIRE(start != std::string::npos);
        REQUIRE(next != std::string::npos);
        REQUIRE(read < start);
        REQUIRE(start < next);
        const std::string reading = source.substr(read, start - read);
        CHECK(reading.find("GetEntityAnimatorPlaybackQuery") != std::string::npos);
        CHECK(reading.find("execute(") == std::string::npos);
        CHECK(source.substr(start, next - start).find("ForceEntityTransitionToCommand") != std::string::npos);
    }
}
