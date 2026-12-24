#pragma once

#include "BehaviorTreeTypes.hpp"
#include "Blackboard.hpp"
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace behaviortree
{
    // One run of a PlayAnimation node (VK-1894): the state is started once, then only watched.
    struct PlayAnimationRun
    {
        bool started = false;
        float pendingTime = 0.0f;           // seconds spent waiting for the animator to be created
        std::optional<BTNodeStatus> result; // set once the run is over
    };

    struct BTNodeRuntime
    {
        BTNodeStatus lastStatus = BTNodeStatus::Failure;
        int currentChildIndex = 0;
        float elapsedTime = 0.0f;
        int repeatCount = 0;
        bool isFirstTick = true;

        // Last COMPLETED (non-Running) result, for the runtime debugger's "last result" column
        // (VK-1457). Updated in tickNode whenever a node returns a terminal status; distinct from
        // lastStatus, which can be Running.
        BTNodeStatus lastCompletedStatus = BTNodeStatus::Failure;

        PlayAnimationRun playAnimation;
    };

    // The running Cooldown timers of a tree (VK-1894). Kept apart from nodeStates, which a finished Sequence,
    // Selector or Repeater erases, and from the nested runtimes, which are dropped when their tree finishes.
    struct CooldownTimers
    {
        std::shared_ptr<const BehaviorTreeData> data;                         // nested only: the tree the ids belong to
        std::unordered_map<uint32_t, float> remaining;                        // Cooldown node id -> seconds left (> 0)
        std::unordered_map<uint32_t, std::shared_ptr<CooldownTimers>> nested; // by DynamicSubTree node id

        void advance(float dt);
    };

    // Live state for a Service node (VK-1456). Kept SEPARATE from BTNodeRuntime/nodeStates:
    // service lifetime is owned by the end-of-tick "active-set diff", not by abort/reset erases.
    struct ServiceState
    {
        bool tickedThisFrame = false;
        float accumulator = 0.0f;
        float currentInterval = 0.0f;
        uint32_t fireCount = 0;
    };

    // Memoized result of a BlackboardCondition, keyed by the watched key's blackboard version.
    // Presence in the map == validity; the version compare self-heals stale entries.
    struct ConditionCacheEntry
    {
        uint64_t version = 0;
        bool result = false;
    };

    // MoveTo parameters (VK-1660), read from the node's properties by tickTask.
    struct MoveToRequest
    {
        std::string targetKey = "target"; // Vec3, Entity, or Int (entity id, -1 = none) key
        float arrivalDistance = 0.5f;     // succeeds within this distance of the target (m)
        float repathDistance = 1.0f;      // re-issue the destination once the target moved this far (0 = never)
        bool stopOnArrival = true;        // stop the agent when the task succeeds
    };

    // EnvironmentQuery parameters (VK-1660), read from the node's properties by tickTask.
    struct EnvironmentQueryRequest
    {
        std::string queryName;              // EQS template (assets/eqs/<Name>.vfEQSQuery)
        std::string resultKey = "eqsResult"; // Vec3 key: the best candidate's position
        std::string targetKey;              // optional Entity / Vec3 / Int key: the query's target ("" = none)
        std::string resultEntityKey;        // optional Entity / Int key: the best candidate's entity ("" = unused)
    };

    // FollowRoute parameters (VK-1660), read from the node's properties by tickTask.
    struct FollowRouteRequest
    {
        std::string routeKey = "route";  // Entity (or Int entity id) key holding the route container
        RouteMode mode = RouteMode::Loop;
        float arrivalDistance = 1.0f;    // a marker counts as reached within this distance (m)
        float dwell = 0.0f;              // seconds to wait at each marker
        bool startAtNearest = true;      // begin at the nearest marker instead of the first
        float legTimeout = 30.0f;        // seconds per leg before the task fails (0 = never)
    };

    // What the owner's animator does on its base layer (VK-1894), read by PlayAnimation every tick.
    struct AnimationPlayback
    {
        bool ready = false;   // an animator runs; the fields after pending are only valid then
        bool pending = false; // none yet, but the entity has an animator asset, so one is about to be created
        std::string stateName;
        float normalizedTime = 0.0f;  // 0..1: a one-shot holds at 1, a loop wraps before it
        float durationSeconds = 0.0f; // 0 = a state without a clip
        uint32_t loopCount = 0;       // wraps since the state was entered
    };

    class IBTTaskExecutor
    {
    public:
        virtual ~IBTTaskExecutor() = default;

        virtual BTNodeStatus executeMoveTo(services::EntityHandle entity,
                                           const MoveToRequest& request,
                                           Blackboard& blackboard,
                                           bool isFirstTick) = 0;

        // VK-1894: PlayAnimation's two halves. The runtime decides when a run starts and when it is over, so
        // reading the playback must never touch the animator.
        virtual AnimationPlayback getAnimationPlayback(services::EntityHandle entity) = 0;

        // Restarts the state from its beginning. False when the animator has no such state.
        virtual bool startAnimationState(services::EntityHandle entity, const std::string& stateName) = 0;

        virtual BTNodeStatus executeScriptTask(services::EntityHandle entity,
                                                const std::string& scriptPath,
                                                const std::string& className,
                                                Blackboard& blackboard,
                                                float deltaTime) = 0;

        virtual BTNodeStatus executeLog(const std::string& message, LogLevel level) = 0;

        // `node` identifies the query in flight (an entity may run several EnvironmentQuery nodes).
        virtual BTNodeStatus executeEnvironmentQuery(
            services::EntityHandle entity,
            const BTNode& node,
            const EnvironmentQueryRequest& request,
            Blackboard& blackboard,
            bool isFirstTick) = 0;

        virtual BTNodeStatus executeLineOfSight(services::EntityHandle entity,
                                                 const std::string& targetKey,
                                                 float maxDistance,
                                                 float eyeOffset,
                                                 Blackboard& blackboard) = 0;

        // Called when a Running task node is aborted (observer abort / self abort)
        // so the executor can cancel in-flight side effects (nav requests, EQS queries, scripts)
        virtual void onAbort(services::EntityHandle entity, const BTNode& node)
        {
            (void)entity;
            (void)node;
        }

        // Service lifecycle hooks (VK-1456). Non-pure so existing executors/mocks keep compiling.
        // onServiceStart: branch containing this Service just became active.
        // onServiceTick:  a scheduled service fire (interval elapsed, or run-on-activation).
        // onServiceEnd:   branch left the active path (abort/reset/detach) — cancel in-flight async.
        virtual void onServiceStart(services::EntityHandle entity, const BTNode& node, Blackboard& blackboard)
        {
            (void)entity;
            (void)node;
            (void)blackboard;
        }

        virtual void onServiceTick(services::EntityHandle entity, const BTNode& node, Blackboard& blackboard, float deltaTime)
        {
            (void)entity;
            (void)node;
            (void)blackboard;
            (void)deltaTime;
        }

        virtual void onServiceEnd(services::EntityHandle entity, const BTNode& node, Blackboard& blackboard)
        {
            (void)entity;
            (void)node;
            (void)blackboard;
        }

        // Built-in patrol (VK-1660). Non-pure so existing executors/mocks keep compiling; an executor
        // without route support fails the task.
        virtual BTNodeStatus executeFollowRoute(services::EntityHandle entity,
                                                const BTNode& node,
                                                const FollowRouteRequest& request,
                                                Blackboard& blackboard,
                                                float deltaTime,
                                                bool isFirstTick)
        {
            (void)entity;
            (void)node;
            (void)request;
            (void)blackboard;
            (void)deltaTime;
            (void)isFirstTick;
            return BTNodeStatus::Failure;
        }
    };

    class BehaviorTreeRuntime
    {
    public:
        // Resolves a DynamicSubTree's target path to its (immutable, possibly cached) tree data.
        // Injected by the adapter (getOrLoadTree); left null in unit tests that don't use dynamic subtrees.
        using TreeResolver = std::function<std::shared_ptr<const BehaviorTreeData>(const std::string& path)>;

    private:
        // Immutable tree data, shared between all runtimes attached to the same asset path.
        // All mutable per-agent state lives in nodeStates/blackboard.
        std::shared_ptr<const BehaviorTreeData> treeData;
        services::EntityHandle ownerEntity;
        Blackboard blackboard;
        std::unordered_map<uint32_t, BTNodeRuntime> nodeStates;

        // VK-1456 reactivity state. serviceStates is owned by the end-of-tick diff (endInactiveServices),
        // not by abort/reset. conditionCache is a pure optimization self-healed by blackboard versions.
        std::unordered_map<uint32_t, ServiceState> serviceStates;
        std::unordered_map<uint32_t, ConditionCacheEntry> conditionCache;

        // VK-1457 dynamic subtree state. One nested runtime per DynamicSubTree node, keyed by node id.
        // `path` + `data` record what it was built from so a runtime path swap or asset hot-reload
        // (data pointer changes) triggers a rebuild.
        struct NestedSubtree
        {
            std::unique_ptr<BehaviorTreeRuntime> runtime;
            std::string path;
            std::shared_ptr<const BehaviorTreeData> data;
        };
        std::unordered_map<uint32_t, NestedSubtree> nestedRuntimes;

        // VK-1894: never null. A nested runtime shares the entry its parent keeps for it.
        std::shared_ptr<CooldownTimers> cooldowns = std::make_shared<CooldownTimers>();

        TreeResolver treeResolver;
        // Shared down the nesting chain so a live SetDynamicSubtree injection reaches every level.
        std::shared_ptr<std::unordered_map<std::string, std::string>> injections =
            std::make_shared<std::unordered_map<std::string, std::string>>();
        int nestingDepth = 0;
        std::vector<std::string> ancestorPaths; // normalized paths on the active nesting stack (cycle guard)
        std::unordered_set<uint32_t> loggedDynamicErrors; // throttles cycle/depth error logs to once per node

        // VK-1457 debugger recording (only the debug-target runtime enables this).
        bool debugRecording = false;
        uint64_t recordTickIndex = 0;
        std::vector<BTAbortRecord> abortRecords;
        std::vector<BTExecutionEvent> executionEvents;
        std::string activeDynamicSubtreePath;
    public:
        void init(std::shared_ptr<const BehaviorTreeData> data, services::EntityHandle entity);
        BTNodeStatus tick(float deltaTime, IBTTaskExecutor* executor);
        void reset();

        // Fire onServiceEnd for every currently-active service and clear them. Call from the executor
        // (e.g. adapter detach/disable/stopAll/reload) before a runtime stops being ticked, since the
        // end-of-tick diff can only run while tick() is being called. Recurses into nested dynamic subtrees.
        void endAllServices(IBTTaskExecutor* executor);

        // VK-1457: abort the whole tree from the root (fires onAbort for running tasks + onServiceEnd),
        // then drop nested dynamic subtrees. Used by the adapter on detach/stop.
        void abortAll(IBTTaskExecutor* executor);

        // VK-1457 dynamic-subtree wiring. Set once after init(); preserved across a re-init (hot reload).
        void setTreeResolver(TreeResolver resolver) { treeResolver = std::move(resolver); }
        void setDynamicInjection(const std::string& tag, const std::string& path);
        void clearDynamicInjection(const std::string& tag);
        // Seed the cycle/depth guard. Root: depth 0 with its own normalized path as the sole ancestor.
        void setNestingContext(int depth, std::vector<std::string> ancestors);

        // VK-1457 debugger. When enabled (only for the debug-target runtime), the tick records a bounded
        // execution-event history + abort records; disabled runtimes pay nothing. Turning recording on
        // clears any stale history so each debug session starts fresh.
        void setDebugRecording(bool enabled)
        {
            if (enabled && !debugRecording) clearDebugHistory();
            debugRecording = enabled;
        }
        bool isDebugRecording() const { return debugRecording; }
        void clearDebugHistory();
        const std::vector<BTAbortRecord>& getAbortRecords() const { return abortRecords; }
        const std::vector<BTExecutionEvent>& getExecutionEvents() const { return executionEvents; }
        const std::string& getActiveDynamicSubtreePath() const { return activeDynamicSubtreePath; }

        Blackboard& getBlackboard() { return blackboard; }
        const Blackboard& getBlackboard() const { return blackboard; }

        const BehaviorTreeData& getTreeData() const { return *treeData; }
        bool hasTreeData() const { return treeData != nullptr; }
        services::EntityHandle getOwnerEntity() const { return ownerEntity; }
        const std::unordered_map<uint32_t, BTNodeRuntime>& getNodeStates() const { return nodeStates; }

    private:
        BTNodeStatus tickNode(uint32_t nodeId, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickComposite(const BTNode& node, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickDecorator(const BTNode& node, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickService(const BTNode& node, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickTask(const BTNode& node, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickDynamicSubTree(const BTNode& node, float dt, IBTTaskExecutor* executor);
        BTNodeStatus tickPlayAnimation(const BTNode& node, float dt, BTNodeRuntime& state, IBTTaskExecutor* executor);

        // Abort + drop the nested dynamic-subtree runtime attached to nodeId, if any.
        void teardownNested(uint32_t nodeId, IBTTaskExecutor* executor);

        // Bounded-ring history recorders (no-ops unless debugRecording).
        void recordExecutionEvent(BTEventType type, uint32_t nodeId, BTNodeStatus status);
        void recordAbort(uint32_t nodeId, const std::string& reason);

        BTNodeRuntime& getNodeState(uint32_t nodeId);
        void resetSubtreeState(uint32_t nodeId, IBTTaskExecutor* executor);
        // VK-1894: the finished nodes below (and at) nodeId start a new run on their next tick (isFirstTick).
        // Erases nothing, and leaves a node that still runs (a Parallel's sibling) alone.
        void markRestart(uint32_t nodeId);
        void abortSubtree(uint32_t nodeId, IBTTaskExecutor* executor);
        bool evaluateCondition(const BTNode& node) const;

        // Version-gated re-evaluation of a BlackboardCondition (identical result to evaluateCondition,
        // but skips the compare while the watched key's blackboard version is unchanged).
        bool observeCondition(const BTNode& node);

        // End-of-tick reconciliation: any service not visited this frame left the active path -> end it.
        void endInactiveServices(IBTTaskExecutor* executor);

        // Deterministic per-fire interval: base +/- randomDeviation, reproducible from (entity,node,fire).
        float computeServiceInterval(const BTNode& node, uint32_t fireCount) const;
    };
}
