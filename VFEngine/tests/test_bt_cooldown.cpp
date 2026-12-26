#include <doctest.h>
#include <behaviortree/BehaviorTreeRuntime.hpp>
#include <behaviortree/BehaviorTreeTypes.hpp>
#include <behaviortree/Blackboard.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// VK-1894: a Cooldown kept its timer in its node state, which a finished Sequence, Selector or Repeater erases, so
// Selector[Cooldown[Attack], ...] never cooled down; and the timer ran only while the node itself was ticked.

namespace
{
    namespace bt = behaviortree;
    using Status = bt::BTNodeStatus;
    using Type = bt::BTNodeType;

    constexpr float kFrame = 0.125f; // exact in binary
    constexpr float kCooldown = 4.0f * kFrame;

    // Log nodes are the tasks; MoveTo runs until it is aborted.
    struct LogRecorder : bt::IBTTaskExecutor
    {
        std::vector<std::string> log;
        int moveTicks = 0;

        Status executeLog(const std::string& message, bt::LogLevel) override
        {
            log.push_back(message);
            return Status::Success;
        }
        Status executeMoveTo(services::EntityHandle, const bt::MoveToRequest&, bt::Blackboard&, bool) override
        {
            ++moveTicks;
            return Status::Running;
        }
        bt::AnimationPlayback getAnimationPlayback(services::EntityHandle) override { return {}; }
        bool startAnimationState(services::EntityHandle, const std::string&) override { return false; }
        Status executeScriptTask(services::EntityHandle, const std::string&, const std::string&, bt::Blackboard&,
                                 float) override
        {
            return Status::Failure;
        }
        Status executeEnvironmentQuery(services::EntityHandle, const bt::BTNode&, const bt::EnvironmentQueryRequest&,
                                       bt::Blackboard&, bool) override
        {
            return Status::Failure;
        }
        Status executeLineOfSight(services::EntityHandle, const std::string&, float, float, bt::Blackboard&) override
        {
            return Status::Failure;
        }
    };

    struct TreeBuilder
    {
        bt::BehaviorTreeData data;

        TreeBuilder()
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

        void addLog(uint32_t id, uint32_t parent, const std::string& message)
        {
            add(id, Type::Log, parent).properties = {{"message", message}};
        }

        // Cooldown(id) over Log(id + 1).
        void addAttack(uint32_t id, uint32_t parent)
        {
            add(id, Type::Cooldown, parent).properties = {{"cooldownTime", kCooldown}};
            addLog(id + 1, id, "attack");
        }

        void addAlert(uint32_t id, uint32_t parent)
        {
            add(id, Type::BlackboardCondition, parent).properties = {{"key", std::string("alert")},
                                                                     {"compareOp", std::string("==")},
                                                                     {"compareValue", true},
                                                                     {"abortMode", std::string("LowerPriority")}};
        }

        std::shared_ptr<const bt::BehaviorTreeData> share() const { return std::make_shared<bt::BehaviorTreeData>(data); }
    };

    void tickFrames(bt::BehaviorTreeRuntime& runtime, LogRecorder& executor, int count)
    {
        for (int i = 0; i < count; ++i)
            runtime.tick(kFrame, &executor);
    }

    using Log = std::vector<std::string>;
}

TEST_SUITE("BTCooldown")
{
    TEST_CASE("VK-1894 a Cooldown under a Selector that finishes cools down")
    {
        TreeBuilder tree;
        tree.add(2, Type::Selector, 1);
        tree.addAttack(3, 2);
        tree.addLog(5, 2, "idle");
        bt::BehaviorTreeRuntime runtime;
        runtime.init(tree.share(), services::EntityHandle{1});
        LogRecorder executor;
        tickFrames(runtime, executor, 9);
        CHECK((executor.log == Log{"attack", "idle", "idle", "idle", "attack", "idle", "idle", "idle", "attack"}));
    }

    TEST_CASE("VK-1894 a Cooldown under a Repeater cools down between the repeats")
    {
        TreeBuilder tree;
        tree.add(2, Type::Repeater, 1).properties = {{"repeatCount", int32_t{0}}};
        tree.addAttack(3, 2);
        bt::BehaviorTreeRuntime runtime;
        runtime.init(tree.share(), services::EntityHandle{1});
        LogRecorder executor;
        tickFrames(runtime, executor, 4);
        CHECK(executor.log.size() == 1);
        tickFrames(runtime, executor, 1);
        CHECK(executor.log.size() == 2);
    }

    TEST_CASE("VK-1894 the cooldown runs on while the tree is in another branch")
    {
        TreeBuilder tree;
        tree.add(2, Type::Selector, 1);
        tree.addAttack(3, 2);
        tree.add(5, Type::Wait, 2).properties = {{"duration", 6.0f * kFrame}};
        bt::BehaviorTreeRuntime runtime;
        runtime.init(tree.share(), services::EntityHandle{1});
        LogRecorder executor;
        tickFrames(runtime, executor, 7); // the attack, then the whole Wait: the Cooldown is only ticked on frame 2
        CHECK(executor.log.size() == 1);
        tickFrames(runtime, executor, 1);
        CHECK(executor.log.size() == 2);
    }

    TEST_CASE("VK-1894 an abort keeps a running cooldown and starts none")
    {
        SUBCASE("the branch is aborted after its attack")
        {
            TreeBuilder tree;
            tree.add(2, Type::Selector, 1);
            tree.addAlert(3, 2);
            tree.addLog(4, 3, "alarm");
            tree.add(5, Type::Sequence, 2);
            tree.addAttack(6, 5);
            tree.add(8, Type::MoveTo, 5);
            bt::BehaviorTreeRuntime runtime;
            runtime.init(tree.share(), services::EntityHandle{1});
            LogRecorder executor;
            runtime.getBlackboard().set("alert", false);
            tickFrames(runtime, executor, 1);
            runtime.getBlackboard().set("alert", true);
            tickFrames(runtime, executor, 1);
            runtime.getBlackboard().set("alert", false);
            tickFrames(runtime, executor, 2);
            CHECK((executor.log == Log{"attack", "alarm"}));
            tickFrames(runtime, executor, 1);
            CHECK((executor.log == Log{"attack", "alarm", "attack"}));
        }
        SUBCASE("the child is aborted")
        {
            TreeBuilder tree;
            tree.add(2, Type::Selector, 1);
            tree.addAlert(3, 2);
            tree.addLog(4, 3, "alarm");
            tree.add(5, Type::Cooldown, 2).properties = {{"cooldownTime", kCooldown}};
            tree.add(6, Type::MoveTo, 5);
            bt::BehaviorTreeRuntime runtime;
            runtime.init(tree.share(), services::EntityHandle{1});
            LogRecorder executor;
            runtime.getBlackboard().set("alert", false);
            tickFrames(runtime, executor, 1);
            runtime.getBlackboard().set("alert", true);
            tickFrames(runtime, executor, 1);
            CHECK((executor.log == Log{"alarm"}));
            CHECK(executor.moveTicks == 1);
            runtime.getBlackboard().set("alert", false);
            tickFrames(runtime, executor, 1);
            CHECK(executor.moveTicks == 2);
        }
    }

    TEST_CASE("VK-1894 a full reset clears the cooldown, and the node state shows the time left")
    {
        TreeBuilder tree;
        tree.addAttack(2, 1);
        bt::BehaviorTreeRuntime runtime;
        runtime.init(tree.share(), services::EntityHandle{1});
        LogRecorder executor;

        CHECK(runtime.tick(kFrame, &executor) == Status::Success);
        CHECK(runtime.getNodeStates().at(2).elapsedTime == kCooldown);
        CHECK(runtime.tick(kFrame, &executor) == Status::Failure);
        CHECK(runtime.getNodeStates().at(2).elapsedTime == kCooldown - kFrame);
        CHECK(executor.log.size() == 1);

        runtime.reset();
        CHECK(runtime.tick(kFrame, &executor) == Status::Success);
        CHECK(executor.log.size() == 2);

        runtime.init(tree.share(), services::EntityHandle{1});
        CHECK(runtime.tick(kFrame, &executor) == Status::Success);
        CHECK(executor.log.size() == 3);
    }

    TEST_CASE("VK-1894 a dynamic subtree keeps its cooldowns between its runs")
    {
        // Selector [ DynamicSubTree -> Cooldown[attack], Wait ]: the nested runtime is dropped on every finish.
        TreeBuilder child;
        child.addAttack(2, 1);
        TreeBuilder parent;
        parent.add(2, Type::Selector, 1);
        parent.add(3, Type::DynamicSubTree, 2).properties = {{"defaultTreePath", std::string("child")}};
        parent.add(4, Type::Wait, 2).properties = {{"duration", 2.0f * kFrame}};

        std::shared_ptr<const bt::BehaviorTreeData> resolved = child.share();
        bt::BehaviorTreeRuntime runtime;
        runtime.init(parent.share(), services::EntityHandle{1});
        runtime.setTreeResolver([&resolved](const std::string&) { return resolved; });
        runtime.setNestingContext(0, {"parent"});
        LogRecorder executor;

        // Attack, then two Waits of two frames: the subtree is entered again on frames 2 and 4, still cooling down.
        tickFrames(runtime, executor, 5);
        CHECK(executor.log.size() == 1);
        tickFrames(runtime, executor, 1);
        CHECK(executor.log.size() == 2);

        // A reloaded tree starts without the old one's cooldowns.
        resolved = child.share();
        tickFrames(runtime, executor, 1);
        CHECK(executor.log.size() == 3);
    }
}
