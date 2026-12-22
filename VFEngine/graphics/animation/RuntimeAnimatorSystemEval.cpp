#include "RuntimeAnimatorSystem.hpp"
#include "AnimationLayerStack.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "threading/JobSystem.hpp"
#include "threading/ParallelView.hpp"
#include "threading/TaskProfiler.hpp"
#include <array>
#include <chrono>

namespace animation
{
    void RuntimeAnimatorSystem::gatherEvalCandidates(
        std::vector<EvalCandidate>& evalCandidates,
        ActiveAnimatorList& lodInterpolateEntities,
        ActiveAnimatorList& advanceOnly)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        // Phase A (main thread): build a stable-order work list of eligible animators and
        // pre-ensure their persistent LOD-state entries. unordered_map nodes are pointer-stable,
        // so capturing the EntityAnimationLODState* lets the parallel phase do pure lookups with
        // no structural mutation.
        struct WorkItem
        {
            entt::entity entity;
            AnimationLayerStack* anim;
            EntityAnimationLODState* lod;
        };
        std::vector<WorkItem> work;
        work.reserve(animators.size());
        for (auto& [entity, animator] : animators)
        {
            if (!animator || !animator->isInitialized() || !animator->isPlaying())
                continue;
            if (!registry.valid(entity))
                continue;
            work.push_back({entity, animator.get(), &entityLODStates[entity]});
        }

        const uint32_t workCount = static_cast<uint32_t>(work.size());
        if (workCount == 0)
            return;

        // Pre-create the only storage the parallel body touches so concurrent all_of/get are pure
        // reads (EnTT's non-const accessors would otherwise assure<T>() and race the storage map).
        threading::assureStorages<components::WorldTransformComponent>(registry);

        // Per-index output slot: written by exactly one worker, so no contention and the canonical
        // (animators-iteration) order is reproduced by walking perIndex[0..N) in the merge.
        struct SlotResult
        {
            AnimationLODStep step = AnimationLODStep::AdvanceOnly;
            uint8_t lodLevel = 0;
        };
        std::vector<SlotResult> perIndex(workCount);

        // Order-independent accumulators (culled count, LOD histogram) kept thread-local, then summed.
        const uint32_t slotCount = threading::JobSystem::instance().getThreadCount() + 1;
        std::vector<uint32_t> tlCulled(slotCount, 0);
        std::vector<std::array<uint32_t, 4>> tlLodCounts(slotCount, std::array<uint32_t, 4>{});

        auto processRange = [&](uint32_t begin, uint32_t end, uint32_t slot)
        {
            for (uint32_t i = begin; i < end; ++i)
            {
                const WorkItem& item = work[i];
                EntityAnimationLODState& lodState = *item.lod;

                // VK-1850: a culled animator still advances (perIndex stays AdvanceOnly); it only has no pose. Before,
                // it stood still, so its events, transitions and root motion depended on where the camera looked.
                if (!isEntityInFrustum(item.entity, registry))
                {
                    ++tlCulled[slot];
                    lodManager.planStep(lodState, 0.0f, false, false);
                    continue;
                }

                float distSq = 0.0f;
                if (cullingContext.enabled)
                {
                    if (registry.all_of<components::WorldTransformComponent>(item.entity))
                    {
                        const auto& wt = registry.get<components::WorldTransformComponent>(item.entity);
                        glm::vec3 pos = glm::vec3(wt.worldMatrix[3]);
                        glm::vec3 diff = pos - cullingContext.cameraPos;
                        distSq = glm::dot(diff, diff);
                    }
                }

                // VK-1410: a root-motion-driven NavmeshAgent is posed every frame. The pin once kept its ground speed
                // independent of the camera; since VK-1850 root motion advances every frame at any LOD, so it now
                // only keeps the feet of such an agent in step with its movement. (Read mirrors the registry reads
                // above.)
                const auto* navAgent = registry.try_get<components::NavmeshAgentComponent>(item.entity);
                const bool pinToLOD0 = navAgent && navAgent->rootMotionDriven;

                perIndex[i].step = lodManager.planStep(lodState, distSq, true, pinToLOD0);
                perIndex[i].lodLevel = static_cast<uint8_t>(lodState.currentLOD);
                ++tlLodCounts[slot][perIndex[i].lodLevel];
            }
        };

        // Phase B: parallelize only when the work is large enough to amortize fork/join overhead.
        if (workCount < threading::PARALLEL_VIEW_THRESHOLD)
        {
            processRange(0, workCount, 0);
        }
        else
        {
            threading::JobSystem::instance().parallelFor(workCount,
                [&processRange, slotCount](uint32_t begin, uint32_t end, uint32_t threadNum)
                {
                    uint32_t slot = threadNum < slotCount ? threadNum : 0;
                    processRange(begin, end, slot);
                }, 64);
        }

        // Phase C (main thread): merge order-independent counters, then replay outputs in canonical
        // order so leader election in classifyInstanceGroups is byte-identical to the serial path.
        std::array<uint32_t, 4> lodTotals{};
        for (uint32_t s = 0; s < slotCount; ++s)
        {
            culledEntityCount += tlCulled[s];
            for (uint8_t l = 0; l < 4; ++l)
                lodTotals[l] += tlLodCounts[s][l];
        }
        for (uint8_t l = 0; l < 4; ++l)
            lodManager.addLODCount(static_cast<AnimationLODLevel>(l), lodTotals[l]);

        for (uint32_t i = 0; i < workCount; ++i)
        {
            const SlotResult& r = perIndex[i];
            if (r.step == AnimationLODStep::Evaluate)
            {
                evalCandidates.push_back({work[i].entity, work[i].anim, r.lodLevel});
                continue;
            }
            advanceOnly.push_back({work[i].entity, work[i].anim});
            if (r.step == AnimationLODStep::Interpolate)
                lodInterpolateEntities.push_back({work[i].entity, work[i].anim});
        }
    }

    void RuntimeAnimatorSystem::classifyInstanceGroups(
        std::vector<EvalCandidate>& evalCandidates,
        ActiveAnimatorList& leadersToEvaluate,
        std::vector<std::pair<entt::entity, AnimationLayerStack*>>& followersToSync)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        for (auto& candidate : evalCandidates)
        {
            if (candidate.anim->isBlending())
            {
                leadersToEvaluate.push_back({candidate.entity, candidate.anim});
                continue;
            }

            const AnimatorStateMachine* baseSM = candidate.anim->getBaseStateMachine();
            const animator::AnimatorState* currentState = baseSM ? baseSM->getCurrentAnimatorState() : nullptr;
            if (!currentState)
            {
                leadersToEvaluate.push_back({candidate.entity, candidate.anim});
                continue;
            }

            std::string animatorPath;
            if (registry.all_of<components::AnimatorComponent>(candidate.entity))
                animatorPath = registry.get<components::AnimatorComponent>(candidate.entity).animatorRef.resolve();

            if (animatorPath.empty())
            {
                leadersToEvaluate.push_back({candidate.entity, candidate.anim});
                continue;
            }

            // Retargeted entities produce target-skeleton-specific poses, so the same
            // animator path can yield different poses per entity — never instance-share them.
            if (retargetContexts.find(candidate.entity) != retargetContexts.end())
            {
                leadersToEvaluate.push_back({candidate.entity, candidate.anim});
                continue;
            }

            float normalizedTime = candidate.anim->getNormalizedTime();
            // VK-1838: root motion on and off give different palettes (the root bone is pinned only while it is
            // sampled), so it is part of the key.
            uint64_t groupKey = computeInstanceGroupKey(animatorPath, currentState->id,
                                                         candidate.lodLevel, normalizedTime,
                                                         baseSM->isRootMotionEnabled());
            auto& group = instanceGroups[groupKey];
            if (group.leader == entt::null)
            {
                group.leader = candidate.entity;
                leadersToEvaluate.push_back({candidate.entity, candidate.anim});
            }
            else
            {
                group.followers.push_back(candidate.entity);
                followersToSync.push_back({candidate.entity, candidate.anim});
            }
        }

        for (const auto& [key, group] : instanceGroups)
            if (!group.followers.empty())
                ++activeInstanceGroupCount;
    }

    void RuntimeAnimatorSystem::evaluateLeadersAndSync(
        ActiveAnimatorList& leadersToEvaluate,
        std::vector<std::pair<entt::entity, AnimationLayerStack*>>& followersToSync,
        const ActiveAnimatorList& advanceOnly,
        FrameAnimators& frame, float deltaTime)
    {
        // VK-1838: one pass over leaders then followers. A leader evaluates its pose; a follower advances its own
        // playhead, transitions, events and root motion without a pose (it shows its leader's palette, copied
        // below). Before, followers never ran, so all of that froze while they followed. Accepted: a follower that
        // changes state this frame shows its leader's old-state palette for that one frame; from the next frame it
        // is grouped by its new state, and leads while it blends.
        const uint32_t leaderCount = static_cast<uint32_t>(leadersToEvaluate.size());
        const uint32_t stackCount = leaderCount + static_cast<uint32_t>(followersToSync.size());
        const auto advanceStack = [&leadersToEvaluate, &followersToSync, leaderCount, deltaTime](uint32_t i)
        {
            if (i < leaderCount)
                leadersToEvaluate[i].second->update(deltaTime);
            else
                followersToSync[i - leaderCount].second->advanceWithoutPose(deltaTime);
        };

        if (stackCount > 1)
        {
            threading::JobSystem::instance().parallelFor(stackCount,
                [&advanceStack](uint32_t begin, uint32_t end)
                {
                    for (uint32_t i = begin; i < end; ++i)
                    {
                        advanceStack(i);
                    }
                }, 1);
        }
        else if (stackCount == 1)
        {
            advanceStack(0);
        }

        // VK-1850: every other playing stack (off screen, frozen at LOD3, or between two LOD1/LOD2 evaluations)
        // advances by the same delta without a pose. Accumulating the skipped time for the next evaluation instead
        // would lose root motion on a loop wrap and report events late. An evaluated stack must not be advanced here
        // first: update(0) after that would overwrite its root delta and clear its events.
        constexpr uint32_t ADVANCE_BATCH = 32; // one step is cheap, so batches are larger than above
        const auto advanceRange = [&advanceOnly, deltaTime](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; ++i)
                advanceOnly[i].second->advanceWithoutPose(deltaTime);
        };
        const uint32_t advanceCount = static_cast<uint32_t>(advanceOnly.size());
        if (advanceCount > ADVANCE_BATCH)
            threading::JobSystem::instance().parallelFor(advanceCount, advanceRange, ADVANCE_BATCH);
        else
            advanceRange(0, advanceCount);

        for (const auto& [key, group] : instanceGroups)
        {
            if (group.followers.empty())
                continue;

            auto leaderIt = animators.find(group.leader);
            if (leaderIt == animators.end())
                continue;

            const auto& leaderMatrices = leaderIt->second->getBoneMatrices();
            for (entt::entity follower : group.followers)
            {
                auto followerIt = animators.find(follower);
                if (followerIt != animators.end())
                {
                    followerIt->second->getMutableBoneMatrices() = leaderMatrices;
                }
            }
        }

        frame.posed = std::move(leadersToEvaluate);
        frame.posed.insert(frame.posed.end(), followersToSync.begin(), followersToSync.end());

        frame.advanced = frame.posed;
        frame.advanced.insert(frame.advanced.end(), advanceOnly.begin(), advanceOnly.end());

        // VK-1829, VK-1838, VK-1850: every playing stack advanced exactly once this frame (leaders by update(), the
        // others by advanceWithoutPose()) and reports its own crossings, once each.
        for (const auto& [entity, anim] : frame.advanced)
        {
            queueFiredEvents(entity, *anim);
        }
    }

    void RuntimeAnimatorSystem::cachePosesAndInterpolate(
        ActiveAnimatorList& posedAnimators,
        const ActiveAnimatorList& lodInterpolateEntities)
    {
        for (auto& [entity, anim] : posedAnimators)
        {
            auto it = entityLODStates.find(entity);
            if (it != entityLODStates.end() &&
                it->second.currentLOD == AnimationLODLevel::LOD1)
            {
                lodManager.cacheEvaluatedPose(it->second, anim->getMutableBoneMatrices());
            }
        }

        for (const auto& [entity, anim] : lodInterpolateEntities)
        {
            auto it = entityLODStates.find(entity);
            if (it != entityLODStates.end())
            {
                uint8_t lodIdx = static_cast<uint8_t>(it->second.currentLOD);
                uint32_t interval = lodManager.getConfig().updateIntervals[lodIdx];
                float t = interval > 0
                    ? static_cast<float>(it->second.framesSinceLastEval) / static_cast<float>(interval)
                    : 0.5f;
                std::vector<glm::mat4> interpolated;
                lodManager.interpolateCachedPoses(it->second, t, interpolated);
                if (!interpolated.empty())
                {
                    anim->getMutableBoneMatrices() = std::move(interpolated);
                    posedAnimators.push_back({entity, anim});
                }
            }
        }
    }

    RuntimeAnimatorSystem::FrameAnimators RuntimeAnimatorSystem::evaluateAnimations(float deltaTime)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        culledEntityCount = 0;
        lodManager.resetLODCounts();
        instanceGroups.clear();
        activeInstanceGroupCount = 0;

        FrameAnimators frame;
        ActiveAnimatorList lodInterpolateEntities;
        ActiveAnimatorList advanceOnly;
        std::vector<EvalCandidate> evalCandidates;

        // Measure the gather phase so the Task Graph Profiler shows before/after numbers.
        // Stamp absolute high_resolution_clock epoch ns for both endpoints — the same time
        // base the task-graph worker bars (TaskGraphBuilder) and the render-thread bar
        // (RenderController) now use. A zero/relative start would drag minStart to 0 in
        // appendToLatestFrame's maxEnd - minStart recompute and corrupt the frame duration.
        auto& profiler = threading::TaskProfiler::instance();
        if (profiler.isEnabled())
        {
            using Clock = std::chrono::high_resolution_clock;
            static const uint32_t gatherThreadId = profiler.getMaxThreadId() + 1;
            auto t0 = Clock::now();
            gatherEvalCandidates(evalCandidates, lodInterpolateEntities, advanceOnly);
            auto t1 = Clock::now();

            threading::TaskProfileEntry entry;
            entry.name = "AnimGather";
            entry.threadId = gatherThreadId;
            entry.startTimeNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count());
            entry.endTimeNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1.time_since_epoch()).count());
            profiler.appendToLatestFrame({entry});
        }
        else
        {
            gatherEvalCandidates(evalCandidates, lodInterpolateEntities, advanceOnly);
        }

        ActiveAnimatorList leadersToEvaluate;
        std::vector<std::pair<entt::entity, AnimationLayerStack*>> followersToSync;

        classifyInstanceGroups(evalCandidates, leadersToEvaluate, followersToSync);
        evaluateLeadersAndSync(leadersToEvaluate, followersToSync, advanceOnly, frame, deltaTime);
        cachePosesAndInterpolate(frame.posed, lodInterpolateEntities);

        return frame;
    }
}
