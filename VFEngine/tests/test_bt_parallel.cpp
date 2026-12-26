#include <doctest.h>
#include <behaviortree/BehaviorTreeRuntime.hpp>
#include <behaviortree/BehaviorTreeTypes.hpp>
#include <behaviortree/BehaviorTreeValidation.hpp>
#include <behaviortree/Blackboard.hpp>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// A Parallel ticked its finished children again, so RequireAll needed every success on the same tick; and neither a
// finished Parallel nor a timed-out TimeLimit aborted what still ran below it, so a MoveTo's agent walked on.

namespace
{
    namespace bt = behaviortree;
    using Status = bt::BTNodeStatus;
    using Type = bt::BTNodeType;

    constexpr float kFrame = 0.125f; // exact in binary, so the Waits end on a frame

    // MoveTo runs until it is aborted; a ScriptTask returns what the test sets for its script.
    struct Recorder : bt::IBTTaskExecutor
    {
        std::unordered_map<std::string, Status> scripts;
        std::unordered_map<std::string, int> scriptTicks;
        bool targetVisible = false;
        std::vector<bool> moveFirstTicks;
        std::vector<uint32_t> aborts;
        std::vector<uint32_t> endedServices;

        Status executeMoveTo(services::EntityHandle, const bt::MoveToRequest&, bt::Blackboard&, bool isFirstTick) override
        {
            moveFirstTicks.push_back(isFirstTick);
            return Status::Running;
        }
        Status executeScriptTask(services::EntityHandle, const std::string& scriptPath, const std::string&,
                                 bt::Blackboard&, float) override
        {
            ++scriptTicks[scriptPath];
            return scripts.at(scriptPath);
        }
        Status executeLineOfSight(services::EntityHandle, const std::string&, float, float, bt::Blackboard&) override
        {
            return targetVisible ? Status::Success : Status::Failure;
        }
        void onAbort(services::EntityHandle, const bt::BTNode& node) override { aborts.push_back(node.id); }
        void onServiceEnd(services::EntityHandle, const bt::BTNode& node, bt::Blackboard&) override
        {
            endedServices.push_back(node.id);
        }
        bt::AnimationPlayback getAnimationPlayback(services::EntityHandle) override { return {}; }
        bool startAnimationState(services::EntityHandle, const std::string&) override { return false; }
        Status executeLog(const std::string&, bt::LogLevel) override { return Status::Success; }
        Status executeEnvironmentQuery(services::EntityHandle, const bt::BTNode&, const bt::EnvironmentQueryRequest&,
                                       bt::Blackboard&, bool) override
        {
            return Status::Failure;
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

        void addParallel(uint32_t id, uint32_t parent, const std::string& policy)
        {
            add(id, Type::Parallel, parent).properties = {{"policy", policy}};
        }
        void addWait(uint32_t id, uint32_t parent, int frameCount)
        {
            add(id, Type::Wait, parent).properties = {{"duration", static_cast<float>(frameCount) * kFrame}};
        }
        void addTimeLimit(uint32_t id, uint32_t parent, int frameCount)
        {
            add(id, Type::TimeLimit, parent).properties = {{"timeLimit", static_cast<float>(frameCount) * kFrame}};
        }
        void addScript(uint32_t id, uint32_t parent, const std::string& path)
        {
            add(id, Type::ScriptTask, parent).scriptPath = path;
        }

        std::shared_ptr<const bt::BehaviorTreeData> share() const { return std::make_shared<bt::BehaviorTreeData>(data); }
        void start() { runtime.init(share(), services::EntityHandle{1}); }

        std::vector<Status> frames(Recorder& executor, int count)
        {
            std::vector<Status> statuses;
            for (int i = 0; i < count; ++i)
                statuses.push_back(runtime.tick(kFrame, &executor));
            return statuses;
        }
    };

    using Statuses = std::vector<Status>;
    using Ids = std::vector<uint32_t>;
    constexpr Status R = Status::Running;
    constexpr Status S = Status::Success;
    constexpr Status F = Status::Failure;
}

TEST_SUITE("BTParallel")
{
    TEST_CASE("a Parallel finishes with its slowest child")
    {
        SUBCASE("RequireAll, on the last success")
        {
            Tree tree;
            tree.addParallel(2, 1, "RequireAll");
            tree.addWait(3, 2, 2);
            tree.addWait(4, 2, 5);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 10);
            CHECK((run == Statuses{R, R, R, R, S, R, R, R, R, S})); // the second run waits for both again
            CHECK(executor.aborts.empty());
        }
        SUBCASE("RequireOne, on the last failure")
        {
            Tree tree;
            tree.addParallel(2, 1, "RequireOne");
            tree.add(3, Type::Inverter, 2);
            tree.addWait(4, 3, 2);
            tree.add(5, Type::Inverter, 2);
            tree.addWait(6, 5, 5);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 5);
            CHECK((run == Statuses{R, R, R, R, F}));
        }
    }

    TEST_CASE("a finished child of a Parallel does not run again until the Parallel starts over")
    {
        Tree tree;
        tree.addParallel(2, 1, "RequireAll");
        tree.addScript(3, 2, "once");
        tree.addScript(4, 2, "long");
        tree.start();
        Recorder executor;
        executor.scripts = {{"once", S}, {"long", R}};
        tree.frames(executor, 3);
        CHECK(executor.scriptTicks["once"] == 1);
        CHECK(executor.scriptTicks["long"] == 3);

        executor.scripts["long"] = S;
        const Statuses run = tree.frames(executor, 2);
        CHECK((run == Statuses{S, S}));
        CHECK(executor.scriptTicks["once"] == 2);
        CHECK(executor.scriptTicks["long"] == 5);
    }

    TEST_CASE("a Service ends when its branch of a Parallel has finished")
    {
        Tree tree;
        tree.addParallel(2, 1, "RequireAll");
        tree.add(3, Type::Service, 2);
        tree.addWait(4, 3, 1);
        tree.addWait(5, 2, 4);
        tree.start();
        Recorder executor;
        const Statuses run = tree.frames(executor, 2);
        CHECK((run == Statuses{R, R}));
        CHECK((executor.endedServices == Ids{3}));
    }

    TEST_CASE("a Parallel that finishes aborts the children that still run")
    {
        SUBCASE("RequireOne, on a success")
        {
            Tree tree;
            tree.addParallel(2, 1, "RequireOne");
            tree.add(3, Type::Sequence, 2);
            tree.addWait(4, 3, 1);
            tree.add(5, Type::MoveTo, 3);
            tree.addWait(6, 2, 3);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 3);
            CHECK((run == Statuses{R, R, S}));
            CHECK((executor.aborts == Ids{5}));
            tree.frames(executor, 1);
            CHECK((executor.moveFirstTicks == std::vector<bool>{true, false, false, true}));
        }
        SUBCASE("RequireAll, on a failure")
        {
            Tree tree;
            tree.addParallel(2, 1, "RequireAll");
            tree.add(3, Type::MoveTo, 2);
            tree.add(4, Type::Inverter, 2);
            tree.addWait(5, 4, 2);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 2);
            CHECK((run == Statuses{R, F}));
            CHECK((executor.aborts == Ids{3}));
            tree.frames(executor, 1);
            CHECK((executor.moveFirstTicks == std::vector<bool>{true, false, true}));
        }
    }

    TEST_CASE("TimeLimit aborts the child it times out")
    {
        SUBCASE("a MoveTo")
        {
            Tree tree;
            tree.addTimeLimit(2, 1, 3);
            tree.add(3, Type::MoveTo, 2);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 4);
            CHECK((run == Statuses{R, R, F, R}));
            CHECK((executor.aborts == Ids{3}));
            CHECK((executor.moveFirstTicks == std::vector<bool>{true, false, true}));
        }
        SUBCASE("the task inside a dynamic subtree")
        {
            Tree child;
            child.add(2, Type::MoveTo, 1);
            const std::shared_ptr<const bt::BehaviorTreeData> resolved = child.share();

            Tree tree;
            tree.addTimeLimit(2, 1, 2);
            tree.add(3, Type::DynamicSubTree, 2).properties = {{"defaultTreePath", std::string("child")}};
            tree.start();
            tree.runtime.setTreeResolver([resolved](const std::string&) { return resolved; });
            tree.runtime.setNestingContext(0, {"parent"});
            Recorder executor;
            const Statuses run = tree.frames(executor, 2);
            CHECK((run == Statuses{R, F}));
            CHECK((executor.aborts == Ids{3, 2})); // the leaf, then the nested tree's MoveTo
        }
        SUBCASE("not a child that finishes in time")
        {
            Tree tree;
            tree.addTimeLimit(2, 1, 3);
            tree.addWait(3, 2, 2);
            tree.start();
            Recorder executor;
            const Statuses run = tree.frames(executor, 2);
            CHECK((run == Statuses{R, S}));
            CHECK(executor.aborts.empty());
        }
    }

    // The two patterns vf://docs/bt names for what a Parallel no longer does by itself.
    TEST_CASE("a check polled under RepeatUntilFail over Inverter ends the MoveTo beside it")
    {
        Tree tree;
        tree.addParallel(2, 1, "RequireOne");
        tree.add(3, Type::MoveTo, 2);
        tree.add(4, Type::RepeatUntilFail, 2);
        tree.add(5, Type::Inverter, 4);
        tree.add(6, Type::LineOfSight, 5);
        tree.start();
        Recorder executor;
        const Statuses run = tree.frames(executor, 3);
        CHECK((run == Statuses(3, R)));
        CHECK(executor.aborts.empty());

        executor.targetVisible = true;
        CHECK(tree.runtime.tick(kFrame, &executor) == S);
        CHECK((executor.aborts == Ids{3}));
    }

    TEST_CASE("a Repeater starts a branch over beside an endless one")
    {
        for (const Status result : {S, F})
        {
            CAPTURE(static_cast<int>(result));
            Tree tree;
            tree.addParallel(2, 1, "RequireAll");
            tree.add(3, Type::MoveTo, 2);
            tree.add(4, Type::Repeater, 2).properties = {{"repeatCount", int32_t{0}}};
            tree.addScript(5, 4, "trip");
            tree.start();
            Recorder executor;
            executor.scripts = {{"trip", result}};
            const Statuses run = tree.frames(executor, 3);
            CHECK((run == Statuses(3, R)));
            CHECK(executor.scriptTicks["trip"] == 3);
            CHECK(executor.aborts.empty());
        }
    }

    TEST_CASE("validation warns when a Parallel can run two movement tasks at once")
    {
        const auto warns = [](const Tree& tree)
        {
            const auto report = bt::validation::validateBehaviorTree(tree.data);
            return std::any_of(report.diagnostics.begin(), report.diagnostics.end(), [](const auto& diagnostic)
            {
                return diagnostic.severity == bt::validation::Severity::Warning && diagnostic.nodeId == 2 &&
                       diagnostic.message.find("more than one MoveTo or FollowRoute") != std::string::npos;
            });
        };

        Tree both;
        both.addParallel(2, 1, "RequireAll");
        both.add(3, Type::MoveTo, 2);
        both.add(4, Type::Sequence, 2);
        both.addWait(5, 4, 1);
        both.add(6, Type::FollowRoute, 4);
        CHECK(warns(both));

        Tree inTurn;
        inTurn.addParallel(2, 1, "RequireAll");
        inTurn.add(3, Type::Sequence, 2);
        inTurn.add(4, Type::MoveTo, 3);
        inTurn.add(5, Type::MoveTo, 3);
        inTurn.addWait(6, 2, 1);
        CHECK_FALSE(warns(inTurn));
    }
}
