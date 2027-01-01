#include "WorldSectorServiceImpl.hpp"
#include "SectorEntitySubtree.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityReference.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include "components/Components.hpp"
#include "world/WorldSectorSerialization.hpp"
#include "world/HLODSerialization.hpp"
#include "scene/EditorSandbox.hpp"
#include "world/SectorAssignment.hpp"
#include "serialization/SceneSerialization.hpp"
#include "serialization/SerializationFileAccess.hpp"
#include "resource/ResourceLoadScheduler.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/render/DebugDrawEvents.hpp"
#include "../../events/render/HLODMeshEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "print/Log.hpp"
#include "math/TransformUtils.hpp"
#include "threading/JobSystem.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <unordered_set>
#include <utility>
#include <nlohmann/json.hpp>

namespace
{
    // ---- VK-1592: priority map for sector / HLOD LoadRequests ----
    //
    // ResourceLoadScheduler::computePriority is
    //     distanceFactor * importanceWeight + hint.priority
    // with distanceFactor = 1 / (1 + distance * 0.01) in (0, 1] and weights
    // Critical 5 / High 3 / Normal 1 / Low 0.5 / Background 0.2.
    //
    // Every existing asset load in the engine passes a DEFAULT LoadHint (Normal + 0.5), so the
    // whole texture/mesh/audio population sits at a flat 1.5; only shaders are Critical. The
    // additive bias below is what makes "activate-ring sectors outrank speculative asset
    // prefetch" unconditional instead of world-scale dependent: with a zero bias a sector
    // 1000 world units out would score ~0.27 and lose to a speculative texture.
    //
    //   activate ring : (0, 3]   + 1.5  ->  always above 1.5, ordered by distance among sectors
    //   HLOD proxy    : (0, 0.5] + 0.5  ->  0.5 .. 1.0, below every asset load, above prefetch
    //   prefetch ring : (0, 0.2] + 0.0  ->  below everything
    constexpr float kSectorActivateBias = 1.5f;
    constexpr float kHlodProxyBias = 0.5f;
    constexpr float kSectorPrefetchBias = 0.0f;

    // Synthetic AssetGUIDs. Sectors and HLOD cells are addressed by coord, never by GUID, and
    // never appear in the asset database - but leaving every request on AssetGUID::invalid()
    // would make findProgress()/cancel() ambiguous across concurrent sector loads. The top 16
    // bits mark the value as synthetic. The profiler resolves these rows through debugName
    // (TaskGraphWindow::loadDisplayName short-circuits on a non-empty name), so they never
    // reach a database lookup.
    constexpr uint64_t kSectorGuidTag = 0xFFF5'0000'0000'0000ull;
    constexpr uint64_t kHlodGuidTag = 0xFFF6'0000'0000'0000ull;

    // VK-1599: the grid is part of the identity, so profiler rows for the same coord on two grids
    // stay distinguishable. Grid 0 keeps the historical spelling.
    std::string sectorDebugName(const char* prefix, uint8_t gridIndex, const world::SectorCoord& coord)
    {
        std::string name(prefix);
        if (gridIndex != world::kPrimaryGridIndex)
            name += "[g" + std::to_string(static_cast<int>(gridIndex)) + "]";
        return name + "(" + std::to_string(coord.x) + "," + std::to_string(coord.z) + ")";
    }

    std::string hlodDebugName(const world::HLODCellCoord& cell)
    {
        return "hlod(" + std::to_string(cell.x) + "," + std::to_string(cell.z) + ",T" +
               std::to_string(static_cast<int>(cell.tier)) + ")";
    }

    // VK-1599: the grid index rides in bits 32-39, exactly where hlodGuidValue below puts the HLOD
    // tier over the same packed coord. The two families never collide - they carry different tags
    // in bits 48-63.
    asset::AssetGUID sectorLoadGuid(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        return asset::AssetGUID::fromValue(kSectorGuidTag | world::sectorRegistrationId(gridIndex, coord));
    }

    uint64_t hlodGuidValue(const world::HLODCellCoord& cell)
    {
        return kHlodGuidTag |
               (static_cast<uint64_t>(cell.tier) << 32) |
               world::sectorCoordToId(world::SectorCoord(cell.x, cell.z));
    }

    // VK-1845: the transform pass runs later in the frame, so an entity spawned in this update has no world matrix
    // yet, and VFXPlayModeHandler starts only the effects of entities that have one. The pass writes it again.
    void addMissingWorldTransforms(const std::vector<uint64_t>& uuids)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        for (const uint64_t uuid : uuids)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity == entt::null || !registry.all_of<components::TransformComponent>(entity) ||
                registry.all_of<components::WorldTransformComponent>(entity))
                continue;

            const glm::mat4 world = scene::composeWorldMatrix(registry, entity);
            registry.emplace<components::WorldTransformComponent>(entity).worldMatrix = world;
        }
    }
}

namespace services
{
    void WorldSectorServiceImpl::update()
    {
#ifdef DEBUG
        // VK-1588: this function is main-thread-only. It mutates the ResourceLoadScheduler
        // singleton, runs a synchronous EventDispatcher::query, reads/writes scene::EntityRegistry,
        // spawns and destroys entities through SectorEntityLoader::update, and edits the scene
        // graph via HLOD proxy load/unload. Both hosts register the "WorldSector" frame task with
        // mainThread=true so it runs as an enki::LambdaPinnedTask on thread 0; this catches a
        // future caller that forgets. Checked before the worldMode guard so the editor confirms it
        // even before a world is opened. Logged once per outcome - a per-frame line would flood the
        // console and the ImGui log buffer.
        {
            static std::atomic<bool> confirmedOnMain{false};
            static std::atomic<bool> offThreadReported{false};
            if (threading::JobSystem::instance().isMainThread())
            {
                if (!confirmedOnMain.exchange(true, std::memory_order_relaxed))
                    vfLogInfo("[WorldSector] update() confirmed on the main thread (enkiTS thread 0)");
            }
            else if (!offThreadReported.exchange(true, std::memory_order_relaxed))
            {
                vfLogError("[WorldSector] update() ran OFF the main thread. The 'WorldSector' frame "
                           "task must be registered with mainThread=true - entity spawn/destroy, "
                           "EntityRegistry access and scene-graph edits here are not thread-safe.");
            }
        }
#endif

        if (!worldMode)
        {
            // VK-1845: a bake that the closing world cancelled is still running until its last cell is done, and
            // createWorld and saveWorld refuse as long as it does.
            hlodBaker.update();
            return;
        }

        auto now = std::chrono::steady_clock::now();
        float deltaTime = std::chrono::duration<float>(now - lastUpdateTime).count();
        lastUpdateTime = now;

        // Build this frame's streaming sources BEFORE anything reads them.
        //
        // VK-1600: promoted from a per-frame local to a service member, because the eviction pools
        // rank against these and two of the three admission sites (the HLOD poll callback, the
        // prefetch submit) are nowhere near the streaming pass's scope.
        //
        // VK-1600 review: hoisted out of the streaming gate as well. They used to be rebuilt inside
        // it, below pollAsyncSectorLoads - yet finalizeSectorLoad, reached only from that poll,
        // ranks every sector it finalizes against them. So every finalize ranked against the
        // PREVIOUS frame's camera, which after a teleport is the wrong side of the world, and on
        // the first frame of a newly loaded world against the previous WORLD's sources. Building
        // them here costs one vector fill on a frame that may not stream and removes the hazard.
        frameStreamingSources.clear();
        auto& sources = frameStreamingSources;
        {
            // Camera is always source[0]. The editor camera isn't an ECS entity - use the cached
            // viewport position.
            world::StreamingSource cameraSrc;
            if (gameplaySession)
            {
                // VK-1593: only the play camera has a look direction to offer. The editor
                // viewport reaches us through CameraPositionUpdatedNotification, which carries
                // position only, so edit-mode streaming stays omni (viewDir zero).
                const CameraPose pose = getPrimaryCameraPose();
                cameraSrc.position = pose.position;
                cameraSrc.viewDir = pose.forward;
            }
            else
            {
                cameraSrc.position = cachedCameraPos;
            }
            if (testStreamingCentre)
            {
                cameraSrc.position = *testStreamingCentre;
                cameraSrc.viewDir = glm::vec3(0.0f); // the camera looks from somewhere else
            }
            cameraSrc.radiusMultiplier = 1.0f;
            cameraSrc.priority = 0;
            cameraSrc.id = 0;
            // VK-1595: the overlay centres on exactly this position, so the panel and the
            // rings it draws can never disagree with the ring the streamer resolved.
            lastStreamingOrigin = cameraSrc.position;
            sources.push_back(cameraSrc);
        }
        // VK-1589: snapshot under the lock, then release it. streamer.update() below is the
        // long call and takes nothing, so holding across it would serialise script
        // registration against the whole streaming pass for no benefit.
        {
            std::lock_guard lock(streamingSourcesMutex);
            sources.reserve(sources.size() + streamingSources.size());
            for (const auto& [id, src] : streamingSources)
                sources.push_back(src);
        }

        // VK-1593: derive per-source velocity before the streamer runs. Script sources get
        // lookahead out of this for free - Streaming::updateWorldSource only ever pushes a
        // position, and the delta is all the lookahead needs.
        updateStreamingSourceVelocities(sources, deltaTime);

        // Edit-mode rail: never auto-unload the sector holding the selected entity - panels
        // and gizmos hold live references to it.
        //
        // VK-1600: resolved before refreshStreamingPools, which has to pin the same sector - a
        // count guardrail that evicted the selection would defeat the unload veto further down.
        resolveEditorHeldSector();

        // VK-1600: re-rank, reconcile and re-pin every resident pool entry against THIS frame's
        // sources, and pick up any capacity change, BEFORE anything below consults the pools for
        // admission. Ranking a candidate against last frame's residents is what would let a pool
        // evict the wrong entry.
        //
        // VK-1600 review: unconditional, NOT inside the streaming gate. This reconcile pass is the
        // only thing anywhere that unpins a loaded-sector entry, so with the gate shut - edit mode
        // without editModeStreaming - a sector finalized by the poll below stayed pinned and held
        // its slot for the life of the world, and no pool could ever come back under budget.
        refreshStreamingPools(sources);

        // Poll completed async sector loads (works in both edit and play mode)
        pollAsyncSectorLoads();

        // Stream sectors during play mode (primary camera distance), and optionally in
        // edit mode off the editor viewport camera when editModeStreaming is enabled.
        // Dirty (unsaved) sectors are never auto-unloaded by the streamer, so edit-mode
        // streaming cannot drop unsaved work.
        // VK-1593: the entity spawn budget below sits outside the streaming gate, so it must start
        // from the plain budget and only be widened on a frame the streamer actually bursted.
        // VK-1595: read through the effective config so a session override governs the live system.
        //
        // VK-1599: the entity spawn queue is shared, so the budget is the MAX over grids (see the
        // burst widening below for why max rather than sum). Edit-mode streaming is likewise a
        // whole-world switch: if ANY grid wants to stream in edit mode, the pass runs and the other
        // grids' streamers simply produce what their own radii ask for.
        int entityBudget = 0;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
            entityBudget = std::max(entityBudget, getEffectiveStreamingConfig(gridIndex).maxEntitiesPerFrame);

        bool streamed = false; // VK-1845: whether this pass changed a sector's state
        heldStreamingActions = 0;

        if (isStreamingActive())
        {
            // Update resource load scheduler with current camera position for priority
            // re-computation. Deliberately still inside the gate: this re-prioritises every queued
            // resource load process-wide, which a world that is not streaming has no business doing.
            resource::ResourceLoadScheduler::instance().update(sources[0].position);

            // VK-1599: one streamer per grid, all fed the SAME source list. Reach is per grid
            // because each streamer carries its own radii; the sources describe where the player
            // is, which is a property of the world, not of a grid.
            //
            // The per-frame load / prefetch / unload budgets are applied INSIDE
            // SectorStreamer::update, so every grid gets its own allowance for free.
            perGridActions.resize(grids.size());
            for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
            {
                auto& runtime = gridRuntime(gridIndex);
                // VK-1845: the streamer knows only the dirty flag, and most component edits set none.
                const auto isHeld = [&](const world::SectorCoord& coord)
                {
                    const auto* sector = runtime.manager.getSector(coord);
                    if (!sector || sector->state != world::SectorState::Loaded)
                        return false; // a prefetched sector holds only bytes
                    if (!isEditorHeldSector(gridIndex, coord) && !keepEditedSector(gridIndex, coord))
                        return false;
                    ++heldStreamingActions;
                    return true;
                };
                runtime.streamer.update(sources, runtime.manager, perGridActions[gridIndex],
                                        &runtime.unreadableSectors, isHeld);
            }
            world::mergeGridStreamingActions(perGridActions, streamingActions);

            // VK-1593: a camera jump invalidates the whole resident ring at once, so the entity
            // spawn budget has to widen with the load budget or the sectors arrive and then
            // trickle their entities in at 8 per frame anyway.
            //
            // VK-1599: SectorEntityLoader is a single shared spawn queue, so this budget is
            // inherently global. Take the MAX over grids rather than the sum - spawning is a
            // whole-process ECS cost, and summing would scale it with grid count. A grid that
            // bursts therefore gets its burst budget without the others inflating it further.
            for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
            {
                if (!gridRuntime(gridIndex).streamer.isBursting())
                    continue;
                entityBudget = std::max(
                    entityBudget,
                    world::effectiveBurstEntities(getEffectiveStreamingConfig(gridIndex)));
            }

            for (const auto& merged : streamingActions)
            {
                const uint8_t gridIndex = merged.gridIndex;
                const auto& action = merged.action;
                auto& runtime = gridRuntime(gridIndex);

                const auto* actionSector = runtime.manager.getSector(action.coord);
                const world::SectorState currentState =
                    actionSector ? actionSector->state : world::SectorState::Unloaded;

                switch (action.target)
                {
                case world::SectorTargetState::Activated:
                    // VK-1600: the loaded-sector guardrail gates HERE rather than inside
                    // handleSectorLoad, so the explicit loadSector() path - scripts, the editor's
                    // Load button - stays budget-free. A user asking for a specific sector is not
                    // speculative streaming.
                    //
                    // Refusing costs one hash lookup and the streamer simply re-offers next
                    // frame, so the steady state is quiet. Because a candidate may only displace
                    // an entry it is clearly nearer than, the sector that goes without is always
                    // the FAR one: the hole opens at the outer edge of the load ring, never under
                    // the camera.
                    if (!admitLoadedSector(gridIndex, action.coord))
                        break;
                    handleSectorLoad(gridIndex, action.coord);
                    break;

                case world::SectorTargetState::Prefetched:
                    handleSectorPrefetch(gridIndex, action.coord);
                    break;

                case world::SectorTargetState::Unloaded:
                    // VK-1591: a prefetched sector never spawned entities and never published SectorActivated - so it must NOT go
                    // through handleSectorUnload, whose SectorDeactivated notification would tear
                    // down terrain tiles this sector never activated.
                    if (currentState == world::SectorState::Prefetching ||
                        currentState == world::SectorState::Prefetched)
                    {
                        handleSectorPrefetchDrop(gridIndex, action.coord);
                        break;
                    }
                    handleSectorUnload(gridIndex, action.coord);
                    break;
                }

                const auto* sectorAfter = runtime.manager.getSector(action.coord);
                if (sectorAfter && sectorAfter->state != currentState)
                    streamed = true;
                else
                    ++heldStreamingActions;
            }

            // HLOD proxy streaming (beyond sector unload radius).
            //
            // VK-1599: bound to the PRIMARY grid. HLOD proxies stand in for landmarks the player
            // can see from far away, which is what grid 0 carries - the small-cell grids exist for
            // clutter that is gone long before a proxy would matter. Keeping one HLOD stack also
            // keeps one .vfHLOD naming convention and one bake inventory.
            if (worldDefinition.hlodConfig.enabled)
            {
                auto& primary = primaryRuntime();
                hlodActions.clear();
                // VK-1595: pause freezes DECISIONS on both rails - otherwise proxies would keep
                // popping in and out around the camera while the sector streamer sat frozen, which
                // is exactly the sector<->HLOD handoff the freeze exists to let you inspect. The
                // poll and the crossfade below are deliberately NOT gated: work already in flight
                // still completes, mirroring pollAsyncSectorLoads sitting outside the gate above.
                //
                // Pause applies to every grid at once (setPaused loops them), so reading the
                // primary grid's freeze state here speaks for all of them.
                if (!primary.streamer.isFrozen())
                {
                    hlodStreamer.update(sources, primary.manager,
                                       worldDefinition.primaryGrid().sectorConfig, hlodActions);
                }

                for (const auto& action : hlodActions)
                {
                    if (action.isLoad)
                    {
                        leavingHlodCells.erase(action.cellCoord);

                        // VK-1594: a proxy that is mid fade-out is reversed rather than reloaded.
                        // submitHlodLoad would refuse the request (the proxy still exists) and
                        // HLODStreamer never re-emits a cell it has already claimed, so without
                        // this the cell would fade to nothing and stay blank for the session.
                        if (hlodProxyManager.getProxy(action.cellCoord) != nullptr)
                        {
                            hlodProxyManager.beginFadeIn(action.cellCoord);
                            continue;
                        }

                        const auto* tierConfig = findHLODTier(action.cellCoord.tier);
                        if (!tierConfig)
                            continue;

                        // VK-1594: the path comes from the per-cell inventory. The old code read
                        // it off the cell's CORNER sector, which is only ever correct for tier 0.
                        const std::string cellPath = resolveHLODCellPath(action.cellCoord, *tierConfig);
                        if (cellPath.empty())
                            continue;

                        if (const auto retry = hlodRetryAt.find(action.cellCoord); retry != hlodRetryAt.end())
                        {
                            if (std::chrono::steady_clock::now() < retry->second)
                            {
                                hlodStreamer.forgetProxy(action.cellCoord);
                                continue;
                            }
                            hlodRetryAt.erase(retry);
                        }

                        // VK-1592: the read is submitted to the scheduler from here rather
                        // than inside HLODProxyManager, which lives in World.dll and would
                        // resolve ResourceLoadScheduler::instance() to a private, never
                        // pumped copy of the singleton (Utilities is a StaticLib).
                        // VK-1600: extracted, because the eviction pool ranks cells by distance
                        // to this same centre and the two must not drift apart.
                        submitHlodLoad(action.cellCoord, cellPath,
                                       hlodCellCenterWorld(action.cellCoord, *tierConfig));
                    }
                    else
                    {
                        // VK-1592: an in-flight read is no longer discarded implicitly by the
                        // proxies map (HLODProxyManager only learns about the cell once the
                        // bytes arrive), so cancel it explicitly or it would resurrect a proxy
                        // the streamer just dropped.
                        cancelHlodRequest(action.cellCoord);

                        const auto* proxy = hlodProxyManager.getProxy(action.cellCoord);
                        const bool visible = proxy &&
                            (proxy->state == world::HLODProxyState::Loaded ||
                             proxy->state == world::HLODProxyState::FadingIn);

                        if (visible)
                        {
                            // VK-1594: fade instead of hard-cutting, once its successors are shown. The
                            // destroy happens below, once the fade has actually run to completion.
                            leavingHlodCells.insert(action.cellCoord);
                        }
                        else
                        {
                            // Nothing on screen yet (bytes still in flight, or no proxy at all),
                            // so there is nothing to fade - drop it immediately.
                            releaseHLODProxy(action.cellCoord);
                        }
                    }
                }

                // Poll before update() so a proxy whose bytes landed this frame still creates
                // its entities this frame, exactly as the old in-manager std::async did.
                pollAsyncHlodLoads();
                std::erase_if(leavingHlodCells, [this](const world::HLODCellCoord& cell)
                {
                    if (hlodProxyManager.getProxy(cell) && isHlodSuccessorPending(cell))
                        return false;
                    hlodProxyManager.beginFadeOut(cell); // nothing when the proxy is gone
                    return true;
                });
                hlodProxyManager.update(*sceneGraph, deltaTime);

                // VK-1594: reap proxies whose fade-out finished on this tick.
                expiredHlodCells.clear();
                hlodProxyManager.collectExpiredProxies(expiredHlodCells);
                for (const auto& expired : expiredHlodCells)
                    releaseHLODProxy(expired);
            }
        }

        // VK-1845: only the pass above collects the HLOD reads. Left in flight they never end, and a repartition refuses
        // while one is. The HLOD streamer asks for these cells again when it runs next.
        if (!(isStreamingActive() && worldDefinition.hlodConfig.enabled))
        {
            if (!hlodRequests.empty())
                drainHlodLoads();
            // VK-1955: nothing would take a proxy away when its sectors load, and they would stand inside it.
            std::vector<std::string> shownProxies;
            hlodProxyManager.collectMeshKeys(shownProxies);
            if (!shownProxies.empty())
                releaseAllHLODProxies();
        }

        drawDebugSectors();

        // VK-1594: pump the async all-tier bake before the incremental re-bake queue - the queue
        // is gated on the baker being idle, so draining a finished bake here lets a queued
        // re-bake start on the very next frame instead of a frame later.
        hlodBaker.update();

        processHLODRegenQueue();

        entityLoader.update(*sceneGraph, entityBudget);
        if (!gameplaySession && entityLoader.pendingUnloadCount() == 0)
            unloadingSubtrees.clear();
        if (entityLoader.pendingLoadCount() == 0)
            repeatedFileEntities.clear();

        // VK-1590: entities spawned this frame whose reference target was ALREADY resident.
        // Batched by the PostLoad hook so the whole spawn budget costs one resolver pass.
        if (!refTargetProbeQueue.empty())
        {
            referenceResolver.onSectorLoaded(refTargetProbeQueue);
            refTargetProbeQueue.clear();
        }

        bool anySectorBecameLoaded = false;

        // Transition sectors from Loading to Loaded once all their entities are processed.
        // VK-1599: per grid, and the grid index goes into every registration id and notification -
        // two grids can hold a sector at the same coord and their GPU slots must not alias.
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
        gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
        {
            // VK-1845: the read counts too. Its entities are queued only once it has landed.
            if (sector.state == world::SectorState::Loading &&
                !gridRuntime(gridIndex).pendingAsyncLoads.contains(sector.coord) &&
                !entityLoader.hasPendingLoadsForSector(gridIndex, sector.coord))
            {
                finishSectorLoad(gridIndex, sector);
                anySectorBecameLoaded = true;
            }
        });
        }

        // VK-1590: single drain point, covering both the already-resident probe above and the
        // sector-completion promotions. Main thread, after every spawn this frame has landed.
        world::SectorRefFieldRegistry::applyResolvedReferences(
            scene::EntityRegistry::getRegistry(), referenceResolver);

        // VK-1590: streamed entities never went through a scene/prefab load, so nothing ever
        // resolved their render-texture source names (camera / RTT entity / material slot
        // bindings) — they were stuck at entt::null for the session. A target that came in with this
        // sector is found by its uuid (VK-1963). Gate it so it costs at most one pass per frame, and
        // only in frames where a sector actually completed.
        if (anySectorBecameLoaded)
        {
            serialization::SceneSerialization::resolveRenderTextureSourceNames();
            // The ledger above does not know a socket that was attached after the world was opened.
            scene::relinkRestoredSockets(scene::EntityRegistry::getRegistry());
        }

        // VK-1846: after the Loading -> Loaded transitions, so an entity that waited for a sector
        // joins it in the same frame, before an edit-mode streamer could unload it again.
        drainPendingSectorAssignments();

        if (streamed || hasStreamingWork())
            quietStreamingPasses = 0;
        else if (quietStreamingPasses < kSettledPasses)
            ++quietStreamingPasses;
    }

    void WorldSectorServiceImpl::finishSectorLoad(uint8_t gridIndex, world::WorldSector& sector)
    {
        sector.state = world::SectorState::Loaded;

        // What is actually in the registry, expanded through each payload's nested children - not the
        // parse-time root list.
        const std::vector<uint64_t> liveEntities = expandLiveUUIDs(sector.entityUUIDs);
        addMissingWorldTransforms(liveEntities);

        // Clear any unconsumed snapshots for this sector's entities. Not the VFX ones: VFXPlayModeHandler reads
        // them in a later frame task, and GetVFXSnapshotQuery takes each one out.
        for (uint64_t uuid : sector.entityUUIDs)
        {
            physicsSnapshots.erase(uuid);
            animationSnapshots.erase(uuid);
            audioSnapshots.erase(uuid);
        }

        ::events::world::SectorLoadedNotification notif;
        notif.gridIndex = gridIndex;
        notif.coord = sector.coord;
        notif.entityCount = static_cast<uint32_t>(sector.entityUUIDs.size());
        ::events::EventDispatcher::instance().publish(notif);

        referenceResolver.onSectorLoaded(liveEntities); // VK-1590
    }

    void WorldSectorServiceImpl::activateResidentSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector)
            return;

        // The bookkeeping of an ordinary load (finalizeSectorLoad), without the file.
        loadedSectorPool.put(world::sectorRegistrationId(gridIndex, coord), /*cost=*/1,
                             streamingFrame,
                             sectorPoolPriority(gridIndex, coord, frameStreamingSources),
                             /*pinned=*/true);
        beginSectorActivation(gridIndex, *sector);
        publishDataLayersLoaded(gridIndex, *sector);
        finishSectorLoad(gridIndex, *sector);
    }

    bool WorldSectorServiceImpl::loadSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto* sector = runtime.manager.getSector(coord);

        // VK-1845: a second read would drop the unsaved entities from the sector's list and clear its dirty flag.
        if (sector && (sector->state == world::SectorState::Loaded || sector->state == world::SectorState::Loading))
            return true;

        if (!sector || sector->filePath.empty())
        {
            vfLogError("Cannot load sector ({},{}) on grid {}: no file path",
                       coord.x, coord.z, static_cast<int>(gridIndex));
            return false;
        }

        // Asked for by name, so a file that could not be read gets a new chance.
        runtime.failedLoads.erase(coord);
        runtime.unreadableSectors.erase(coord);
        restartSettling();
        handleSectorLoad(gridIndex, coord);
        return true;
    }

    bool WorldSectorServiceImpl::unloadSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector)
            return false;

        // VK-1591: an explicit Unload must reach a prefetched sector too, but through the drop
        // path - it never activated, so it must not publish SectorDeactivated.
        if (sector->state == world::SectorState::Prefetching ||
            sector->state == world::SectorState::Prefetched)
        {
            handleSectorPrefetchDrop(gridIndex, coord);
            return true;
        }

        if (sector->state != world::SectorState::Loaded)
            return false;

        // VK-1845: giving up unsaved edits is what the caller asked for. Losing an entity that a file has is not.
        if (!saveRefusal())
        {
            if (const std::string refusal = unloadRefusal(gridIndex, *sector); !refusal.empty())
            {
                vfLogError("Cannot unload sector ({},{}) on grid {}: {}.", coord.x, coord.z,
                           static_cast<int>(gridIndex), refusal);
                return false;
            }
        }

        const std::vector<uint64_t> listed = sector->entityUUIDs;
        restartSettling();
        handleSectorUnload(gridIndex, coord);

        // VK-1845: whoever asks for this gives up what was not saved, so nothing is left to save: Save World leaves
        // the file alone, and a reload queues no entity that is gone. The entities that stayed alive are still
        // listed.
        if (!saveRefusal())
        {
            sector->dirty = false;
            for (const uint64_t uuid : listed)
            {
                if (std::ranges::find(sector->entityUUIDs, uuid) == sector->entityUUIDs.end())
                    unsavedSectorEntities.erase(uuid);
            }
        }
        return true;
    }

    void WorldSectorServiceImpl::beginSectorActivation(uint8_t gridIndex, world::WorldSector& sector)
    {
        const world::SectorCoord coord = sector.coord;
        const world::SectorConfig& config = gridRuntime(gridIndex).manager.getConfig();

        // VK-1599: terrain tiles, ocean tiles and navmesh tiles are driven by the PRIMARY grid
        // only. Every grid overlaps the same ground, so letting each one drive them would
        // double-activate terrain tiles and unbalance the navmesh refcounts. The consumers gate on
        // this flag rather than on the grid index so the rule lives in one place.
        const bool drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);

        // Pre-notify subsystems (e.g. navmesh) so they can begin loading tiles
        // before the sector transitions to Loading and entities begin spawning
        {
            const float sectorSize = config.sectorWorldSize;
            ::events::world::SectorAboutToLoadNotification preNotif;
            preNotif.gridIndex = gridIndex;
            preNotif.drivesWorldSystems = drivesWorldSystems;
            preNotif.coord = coord;
            preNotif.sectorConfig = config;
            preNotif.boundsMin = glm::vec3(
                static_cast<float>(coord.x) * sectorSize, -1000.0f,
                static_cast<float>(coord.z) * sectorSize);
            preNotif.boundsMax = glm::vec3(
                static_cast<float>(coord.x + 1) * sectorSize, 1000.0f,
                static_cast<float>(coord.z + 1) * sectorSize);
            ::events::EventDispatcher::instance().publish(preNotif);
        }

        sector.state = world::SectorState::Loading;

        // Notify subsystems (e.g. terrain) that this sector is now active
        {
            ::events::world::SectorActivatedNotification notif;
            notif.gridIndex = gridIndex;
            notif.drivesWorldSystems = drivesWorldSystems;
            notif.coord = coord;
            notif.sectorConfig = config;
            ::events::EventDispatcher::instance().publish(notif);
        }
    }

    void WorldSectorServiceImpl::handleSectorLoad(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto* sector = runtime.manager.getSector(coord);
        if (!sector || sector->filePath.empty())
            return;

        // VK-1591: a Prefetching sector's read is already on this very queue. Promote in place:
        // publish the activation notifications the prefetch deliberately skipped and flip to
        // Loading. pollAsyncSectorLoads then sees wasPrefetch + state == Loading and hands the
        // arriving bytes straight to the parse hop - zero extra file IO.
        // MUST precede the pendingAsyncLoads.contains() guard below, which is true for exactly
        // this state and would otherwise strand the sector in Prefetching forever.
        if (sector->state == world::SectorState::Prefetching)
        {
            // VK-1592: that read was submitted at prefetch priority (below every asset load).
            // The player is now waiting on it, so lift it into the activate band before it
            // dispatches - otherwise a promoted sector would queue behind speculative texture
            // work. A no-op once the read is already running, which is the common case.
            resource::ResourceLoadScheduler::instance().reprioritize(
                sectorLoadGuid(gridIndex, coord),
                sectorLoadHint(gridIndex, coord, resource::LoadImportance::High, kSectorActivateBias));

            beginSectorActivation(gridIndex, *sector);
            return;
        }

        // Already have a pending async load for this sector
        if (runtime.pendingAsyncLoads.contains(coord))
            return;

        // VK-1591: bytes already resident — activate with zero file IO. Reuses the same async
        // queue and the same Loading -> finalizeSectorLoad -> Loaded path; only the source of the
        // bytes differs.
        if (sector->state == world::SectorState::Prefetched)
        {
            if (runtime.prefetchedBlobs.contains(coord))
            {
                beginSectorActivation(gridIndex, *sector);
                launchParseFromCachedBlob(gridIndex, coord);
                return;
            }
            // Cache lost (mode-change drop, byte-cap eviction): fall through to a file read
            sector->state = world::SectorState::Unloaded;
        }

        // VK-1592: no bespoke concurrency cap any more - the scheduler owns "how many at once",
        // and the activate ring's priority keeps it ahead of prefetches and asset loads.

        std::string filePath = sector->filePath;

        // VK-1591 AC #3 instrumentation: this is the COLD path. It must stay silent for a sector
        // the prefetch ring already brought in.
        vfLogDebug("Sector ({},{}) on grid {} activating with a file read (not prefetched)",
                   coord.x, coord.z, static_cast<int>(gridIndex));

        // Submit BEFORE publishing the activation notifications: a refused submit then leaves
        // nothing to unwind (no SectorActivated without a matching SectorDeactivated). Nothing
        // can observe the gap - the result is only ever consumed by pollAsyncSectorLoads, which
        // runs at the top of the next update().
        if (!submitSectorLoad(gridIndex, coord, resource::LoadImportance::High, kSectorActivateBias,
                sector->metadata.estimatedMemory, /*holdsPrefetchReservation=*/false,
                sectorDebugName("sector", gridIndex, coord),
                [filePath]() -> AsyncSectorLoadResult {
                    AsyncSectorLoadResult result;
                    result.success = world::WorldSectorSerialization::loadSector(
                        filePath, result.entityData, &result.dataLayers);
                    return result;
                }))
        {
            return; // already tracked; the streamer re-emits once it clears
        }

        beginSectorActivation(gridIndex, *sector);
    }

    void WorldSectorServiceImpl::handleSectorPrefetch(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto* sector = runtime.manager.getSector(coord);
        if (!sector || sector->filePath.empty())
            return;
        if (sector->state != world::SectorState::Unloaded)
            return;
        if (runtime.pendingAsyncLoads.contains(coord))
            return;

        // VK-1592: VK-1591's "reserve one of the four concurrency slots for a real activation" is
        // gone with the cap itself. Starvation is now prevented by priority instead - an
        // activate-ring sector scores above 1.5 while a prefetch scores at most 0.2, so the
        // scheduler's max-heap always dispatches activations first.
        //
        // VK-1600: the byte budget is now the prefetch POOL, and it is global across grids -
        // VK-1599 left it per grid precisely because bounding it needed the eviction policy this
        // story adds. Two consequences beyond "it can now evict":
        //   * the read is charged at SUBMIT time, as a PINNED entry sized by the .vfsector
        //     header (which is exactly the blob size, since the blob IS the raw file), so a
        //     burst cannot overshoot by (in-flight x sector size) before the first one lands.
        //     That replaces VK-1591's separate prefetchBytesInFlight counter entirely.
        //   * a refusal now means "everything resident is nearer than this", which is the
        //     correct answer and the reason the ring cannot livelock: re-offering this sector
        //     every frame costs one hash lookup and never a file read.
        const uint64_t reservation = sector->metadata.estimatedMemory;
        const uint64_t poolKey = world::sectorRegistrationId(gridIndex, coord);
        prefetchEvictionScratch.clear();
        const auto admission = prefetchPool.admit(
            poolKey, reservation, streamingFrame,
            sectorPoolPriority(gridIndex, coord, frameStreamingSources), prefetchEvictionScratch);
        executePrefetchEvictions(prefetchEvictionScratch);
        if (admission == PrefetchPool::Admission::Refused)
            return;

        // Untouchable until the bytes land: there is no payload to reclaim yet, and dropping the
        // entry would let a later admission double-spend the budget this read is already using.
        prefetchPool.setPinned(poolKey, true);

        std::string filePath = sector->filePath;

        if (!submitSectorLoad(gridIndex, coord, resource::LoadImportance::Background, kSectorPrefetchBias,
                reservation, /*holdsPrefetchReservation=*/true,
                sectorDebugName("sector prefetch", gridIndex, coord),
                [filePath]() -> AsyncSectorLoadResult {
                    AsyncSectorLoadResult result;
                    result.wasPrefetch = true;
                    result.prefetchBytes = serialization::readSerializationFileBytes(filePath);
                    result.success = !result.prefetchBytes.empty();
                    return result;
                }))
        {
            // Never tracked, so nothing will ever release the reservation - hand it back here or
            // it occupies the budget for the lifetime of the world.
            prefetchPool.remove(poolKey);
            return;
        }

        // Deliberately publishes NOTHING. SectorAboutToLoadNotification drives navmesh tile
        // pre-warm and SectorActivatedNotification drives TERRAIN TILE ACTIVATION - a prefetched
        // sector has no entities and must not pull terrain, or the prefetch ring would cost
        // exactly what it exists to avoid. Both fire on promotion, from beginSectorActivation.
        sector->state = world::SectorState::Prefetching;
    }

    void WorldSectorServiceImpl::launchParseFromCachedBlob(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);

        // Caller has already run beginSectorActivation(). Any refusal here MUST rewind the sector
        // to Unloaded: it is already Loading and the streamer never emits an action for a Loading
        // sector, so leaving it would strand it forever with nothing in flight.
        auto it = runtime.prefetchedBlobs.find(coord);
        if (it == runtime.prefetchedBlobs.end())
        {
            // Blob vanished between the caller's check and here.
            if (auto* sector = runtime.manager.getSector(coord))
                rewindSectorLoad(gridIndex, *sector);
            return;
        }

        std::vector<uint8_t> bytes = std::move(it->second);
        const uint64_t byteCount = bytes.size();
        runtime.prefetchedBytes -= byteCount;
        runtime.prefetchedBlobs.erase(it);
        // VK-1600: the blob is being consumed into an activation, so it stops being prefetch
        // residency. Leaving the entry would charge the sector to the prefetch budget for as
        // long as it stayed loaded - and it is about to be charged to the loaded-sector pool
        // instead, in finalizeSectorLoad.
        prefetchPool.remove(world::sectorRegistrationId(gridIndex, coord));

        const world::WorldSector* source = runtime.manager.getSector(coord);
        std::string label = source ? source->filePath : sectorDebugName("sector", gridIndex, coord);

        // Same priority as a cold activation: this sector is in the activate ring either way,
        // it just skips the file read. estimatedBytes is the parse's own headroom (the blob is
        // already resident and was never in the gate's denominator, so this is not a double
        // count) - the DOM this produces is several times the byte count, so it errs low but in
        // the same spirit as ResourceLoadEstimate's conservative multipliers.
        if (!submitSectorLoad(gridIndex, coord, resource::LoadImportance::High, kSectorActivateBias,
                byteCount, /*holdsPrefetchReservation=*/false,
                sectorDebugName("sector parse", gridIndex, coord),
                [bytes = std::move(bytes), label = std::move(label)]() -> AsyncSectorLoadResult {
                    AsyncSectorLoadResult result;
                    result.success = world::WorldSectorSerialization::loadSectorFromMemory(
                        bytes, result.entityData, &result.dataLayers, label);
                    return result;
                }))
        {
            if (auto* sector = runtime.manager.getSector(coord))
                rewindSectorLoad(gridIndex, *sector);
        }
    }

    void WorldSectorServiceImpl::rewindSectorLoad(uint8_t gridIndex, world::WorldSector& sector)
    {
        // A prefetch announced nothing (see handleSectorPrefetch).
        if (sector.state != world::SectorState::Loading)
        {
            sector.state = world::SectorState::Unloaded;
            return;
        }

        const world::SectorConfig config = gridRuntime(gridIndex).manager.getConfig();
        ::events::world::SectorDeactivatedNotification deactivated;
        deactivated.gridIndex = gridIndex;
        deactivated.drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);
        deactivated.coord = sector.coord;
        deactivated.sectorConfig = config;
        ::events::EventDispatcher::instance().publish(deactivated);

        sector.state = world::SectorState::Unloaded;

        ::events::world::SectorUnloadedNotification unloaded;
        unloaded.gridIndex = gridIndex;
        unloaded.drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);
        unloaded.coord = sector.coord;
        unloaded.sectorConfig = config;
        ::events::EventDispatcher::instance().publish(unloaded);
    }

    void WorldSectorServiceImpl::noteFailedSectorLoad(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        uint8_t& failures = runtime.failedLoads[coord];
        if (failures < kMaxSectorLoadAttempts)
            ++failures;
        if (failures == kMaxSectorLoadAttempts && runtime.unreadableSectors.insert(coord).second)
        {
            const world::WorldSector* sector = runtime.manager.getSector(coord);
            vfLogWarning("[WorldSector] Sector ({},{}) on grid {} ({}) could not be read {} times and is left out until "
                         "it is loaded by hand or Play starts",
                         coord.x, coord.z, static_cast<int>(gridIndex), sector ? sector->filePath : std::string(),
                         static_cast<int>(kMaxSectorLoadAttempts));
        }
    }

    void WorldSectorServiceImpl::handleSectorPrefetchDrop(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector)
            return;

        cancelSectorRequest(gridIndex, coord);
        dropPrefetchedBlob(gridIndex, coord);
        sector->state = world::SectorState::Unloaded;
        // No notifications: nothing was ever activated, so nothing must be deactivated.
    }

    glm::vec3 WorldSectorServiceImpl::sectorCenterWorld(uint8_t gridIndex,
                                                         const world::SectorCoord& coord) const
    {
        // VK-1599: each grid has its own sectorWorldSize, so the same coord names a different patch
        // of world on each - the scheduler's distance-based priority would be wrong for every
        // non-primary grid if this read the primary grid's config.
        const float sectorSize = gridRuntime(gridIndex).manager.getConfig().sectorWorldSize;
        // y stays 0: the streamer's own distance test is 2D, and a uniform camera-height bias
        // shifts every sector equally, so it cannot reorder them.
        return glm::vec3((static_cast<float>(coord.x) + 0.5f) * sectorSize, 0.0f,
                         (static_cast<float>(coord.z) + 0.5f) * sectorSize);
    }

    void WorldSectorServiceImpl::resolveEditorHeldSector()
    {
        selectedSectorCoord.reset();
        selectedSectorGrid = world::kMaxGrids;

        if (gameplaySession)
            return;

        auto selected = ::events::EventDispatcher::instance().query(
            ::events::scene::GetSelectedEntityQuery{});
        if (!selected.has_value())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto entity = internal::fromHandle(*selected);
        if (!registry.valid(entity))
            return;

        auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
        if (!uuidComp)
            return;

        const uint64_t uuid = uuidComp->id.getValue();
        const uint8_t grid = findEntityGrid(uuid);
        if (grid >= gridCount())
            return;

        selectedSectorGrid = grid;
        selectedSectorCoord = gridRuntime(grid).manager.getEntitySector(uuid);
    }

    // ---- VK-1600: streaming memory pools ----

    namespace
    {
        // A source scaled to want twice the radius values a sector twice as far out equally,
        // which is exactly how SectorStreamer applies radiusMultiplier to its thresholds. Guarded
        // because a hand-edited .vfworld or a script could hand us zero or a negative.
        [[nodiscard]] float sourceRadiusScale(const world::StreamingSource& source)
        {
            return source.radiusMultiplier > 0.001f ? source.radiusMultiplier : 1.0f;
        }

        // "Nothing values this entry" - first out. Every real priority is -(distance / sectorSize),
        // i.e. 0 for a sector directly under a source and strictly NEGATIVE everywhere else, so a
        // flat 0.0f here would rank an unrankable entry ABOVE every properly ranked one and make it
        // the LAST candidate for eviction. Mirrors BudgetedEvictionPool's NaN fold exactly.
        inline constexpr float kWorstPoolPriority = -std::numeric_limits<float>::max();
    }

    float WorldSectorServiceImpl::sectorPoolPriority(
        uint8_t gridIndex, const world::SectorCoord& coord,
        const std::vector<world::StreamingSource>& sources) const
    {
        const float sectorSize = gridRuntime(gridIndex).manager.getConfig().sectorWorldSize;
        if (!(sectorSize > 0.0f))
            return kWorstPoolPriority;

        const glm::vec3 center = sectorCenterWorld(gridIndex, coord);
        return poolPriorityAt(center, sectorSize, sources);
    }

    float WorldSectorServiceImpl::hlodPoolPriority(
        const world::HLODCellCoord& cell,
        const std::vector<world::StreamingSource>& sources) const
    {
        // A proxy whose tier config no longer exists cannot be ranked and cannot be re-emitted,
        // so it is exactly what a shrink should take first.
        const auto* tier = findHLODTier(cell.tier);
        if (!tier)
            return kWorstPoolPriority;

        const float sectorSize = primaryRuntime().manager.getConfig().sectorWorldSize;
        if (!(sectorSize > 0.0f))
            return kWorstPoolPriority;

        return poolPriorityAt(hlodCellCenterWorld(cell, *tier), sectorSize, sources);
    }

    float WorldSectorServiceImpl::poolPriorityAt(
        const glm::vec3& center, float sectorSize,
        const std::vector<world::StreamingSource>& sources) const
    {
        float nearest = std::numeric_limits<float>::max();
        for (const auto& source : sources)
        {
            // Same exclusion SectorStreamer::buildSourceEvals makes: a source that wants
            // nothing keeps nothing resident.
            if (source.targetState == world::SectorTargetState::Unloaded)
                continue;

            const float dx = center.x - source.position.x;
            const float dz = center.z - source.position.z;
            const float dist = std::sqrt(dx * dx + dz * dz) / sourceRadiusScale(source);
            nearest = std::min(nearest, dist);
        }

        // No source wants anything, so nothing resident has any value to anyone. Worst, not 0:
        // see kWorstPoolPriority - a flat 0 outranks every real priority instead of leaving the
        // order untouched, which quietly made unrankable entries the last ones evicted.
        if (nearest == std::numeric_limits<float>::max())
            return kWorstPoolPriority;

        // Negated so HIGHER = nearer = keep, matching PriorityHysteresis. Expressed in SECTORS
        // so kEvictionHysteresisSectors is directly comparable to it.
        return -(nearest / sectorSize);
    }

    glm::vec3 WorldSectorServiceImpl::hlodCellCenterWorld(const world::HLODCellCoord& cell,
                                                          const world::HLODTierConfig& tier) const
    {
        const int32_t cellSize = world::effectiveCellSize(tier);
        const world::SectorCoord origin = world::cellOriginSector(cell, tier);
        const float sectorSize = primaryRuntime().manager.getConfig().sectorWorldSize;
        const float half = static_cast<float>(cellSize) * 0.5f;
        return glm::vec3((static_cast<float>(origin.x) + half) * sectorSize, 0.0f,
                         (static_cast<float>(origin.z) + half) * sectorSize);
    }

    void WorldSectorServiceImpl::refreshStreamingPools(
        const std::vector<world::StreamingSource>& sources)
    {
        ++streamingFrame;

        // Capacity first: a slider drag or a session override can change it any frame, and the
        // ranking below is what decides who a shrink takes.
        const uint64_t prefetchCap = aggregateGridBudget(&world::SectorStreamingConfig::maxPrefetchBytes);
        const uint64_t hlodCap = aggregateGridBudget(&world::SectorStreamingConfig::maxHLODProxyBytes);
        const uint64_t loadedCap = aggregateGridBudget(&world::SectorStreamingConfig::maxLoadedSectors);

        const bool prefetchCapChanged = prefetchCap != prefetchPool.capacity();
        const bool hlodCapChanged = hlodCap != hlodProxyPool.capacity();
        const bool loadedCapChanged = loadedCap != loadedSectorPool.capacity();

        prefetchPool.setCapacity(prefetchCap);
        hlodProxyPool.setCapacity(hlodCap);
        loadedSectorPool.setCapacity(loadedCap);

        prefetchPool.setHysteresisMargin(world::kEvictionHysteresisSectors);
        hlodProxyPool.setHysteresisMargin(world::kEvictionHysteresisSectors);
        loadedSectorPool.setHysteresisMargin(world::kEvictionHysteresisSectors);

        // Re-rank and re-pin. Neither streamer re-emits for an entry that is already resident,
        // so if the service did not push this in every frame the pools would still be ranking
        // by wherever the camera was when each entry was admitted.
        poolRefreshKeys.clear();
        prefetchPool.forEach([this](uint64_t key, const auto&) { poolRefreshKeys.push_back(key); });
        for (const uint64_t key : poolRefreshKeys)
        {
            const uint8_t gridIndex = world::gridIndexFromRegistrationId(key);
            if (gridIndex >= gridCount())
                continue;
            prefetchPool.touch(key, streamingFrame,
                               sectorPoolPriority(gridIndex,
                                                  world::sectorCoordFromRegistrationId(key), sources));
        }

        // The loaded-sector pool is RECONCILED against sector state rather than merely re-ranked.
        // Its entry is created before handleSectorLoad runs (the gate has to precede the work),
        // and handleSectorLoad has several early returns - a sector that vanished, an activation
        // already tracked, a refused submit. Releasing the entry at each of those would be one
        // more thing to keep in step; restating the invariant once, here, cannot be forgotten.
        poolRefreshKeys.clear();
        loadedSectorPool.forEach([this](uint64_t key, const auto&) { poolRefreshKeys.push_back(key); });
        for (const uint64_t key : poolRefreshKeys)
        {
            const uint8_t gridIndex = world::gridIndexFromRegistrationId(key);
            const world::SectorCoord coord = world::sectorCoordFromRegistrationId(key);
            const world::WorldSector* sector =
                gridIndex < gridCount() ? gridRuntime(gridIndex).manager.getSector(coord) : nullptr;

            // Not resident and not becoming resident: whatever created this entry did not
            // finish, so it must not keep occupying a slot.
            if (!sector || sector->state == world::SectorState::Unloaded)
            {
                loadedSectorPool.remove(key);
                continue;
            }

            loadedSectorPool.touch(key, streamingFrame,
                                   sectorPoolPriority(gridIndex, coord, sources));

            // Three reasons a loaded sector may not be evicted:
            //   * still activating - handleSectorUnload on a half-spawned sector would publish a
            //     teardown for notifications the activation has not finished sending;
            //   * dirty - the dirty-never-unload rule SectorStreamer enforces in its own unload
            //     pass (only a non-dirty Loaded sector is a candidate there). The count guardrail
            //     bypasses that pass, so the rule has to be restated as a pin or unsaved edits
            //     would be thrown away;
            //   * the editor is holding it - panels and gizmos have live references.
            const bool stillActivating = sector->state != world::SectorState::Loaded;
            loadedSectorPool.setPinned(key, stillActivating || sector->dirty ||
                                                isEditorHeldSector(gridIndex, coord));
        }

        poolHlodRefreshKeys.clear();
        hlodProxyPool.forEach([this](const world::HLODCellCoord& cell, const auto&)
                              { poolHlodRefreshKeys.push_back(cell); });
        for (const auto& cell : poolHlodRefreshKeys)
            hlodProxyPool.touch(cell, streamingFrame, hlodPoolPriority(cell, sources));

        // Only on an actual capacity change: trimming every frame would instantly undo an
        // explicit, user-requested load that pushed a pool over budget. That argument holds for
        // the HLOD and loaded-sector pools below, whose entries all correspond to something a user
        // or a script asked for by name.
        //
        // VK-1600 review: it does NOT hold for the prefetch pool, which is a pure speculative byte
        // cache - nothing in it was ever explicitly requested, so there is no user intent to undo.
        // It also needs the extra trigger most: put() and resize() are both documented as "may
        // leave the pool over budget; the next trim() settles it", and pollAsyncSectorLoads
        // resize()s every blob to its landed size. With a capacity change as the only trigger, a
        // pool pushed over by a resize (or by admissions costed at 0, which is what an unreadable
        // sector header yields) had no way back under its cap at all.
        if (prefetchCapChanged || prefetchPool.overBudget())
        {
            prefetchEvictionScratch.clear();
            prefetchPool.trim(prefetchEvictionScratch);
            executePrefetchEvictions(prefetchEvictionScratch);
        }
        if (hlodCapChanged)
        {
            hlodEvictionScratch.clear();
            hlodProxyPool.trim(hlodEvictionScratch);
            executeHlodEvictions(hlodEvictionScratch);
        }
        if (loadedCapChanged)
        {
            loadedEvictionScratch.clear();
            loadedSectorPool.trim(loadedEvictionScratch);
            executeLoadedSectorEvictions(loadedEvictionScratch);
        }
    }

    void WorldSectorServiceImpl::rekeySectorPoolsAfterGridRemoval(uint8_t removedGrid)
    {
        // Only the two sector-keyed pools need this. The HLOD pool keys on HLODCellCoord and is
        // bound to the primary grid, which can never be the one removed.
        auto rekey = [&](PrefetchPool& pool)
        {
            poolRefreshKeys.clear();
            pool.forEach([this](uint64_t key, const auto&) { poolRefreshKeys.push_back(key); });

            // ASCENDING, and this is load-bearing rather than tidiness. The grid index lives in
            // the key's high bits, so ascending key order is ascending grid order, and each entry
            // therefore moves down into the slot the previous grid just vacated. In
            // unordered_map order a grid-3 entry could be re-keyed onto a grid-2 entry that has
            // not moved yet at the SAME coord - put() would overwrite it and the grid-2 entry
            // would be silently lost.
            std::sort(poolRefreshKeys.begin(), poolRefreshKeys.end());

            for (const uint64_t key : poolRefreshKeys)
            {
                const uint8_t grid = world::gridIndexFromRegistrationId(key);
                if (grid < removedGrid)
                    continue; // below the removal point, so its index did not move

                // removeGrid refuses a grid that still owns sector files or resident entities, so
                // the removed grid should hold nothing here. Drop anything that somehow does
                // rather than carry a key naming a grid that no longer exists.
                if (grid == removedGrid)
                {
                    pool.remove(key);
                    continue;
                }

                const auto* entry = pool.find(key);
                if (!entry)
                    continue;

                const auto moved = *entry; // copy before remove() invalidates it
                pool.remove(key);
                pool.put(world::sectorRegistrationId(static_cast<uint8_t>(grid - 1),
                                                     world::sectorCoordFromRegistrationId(key)),
                         moved.cost, moved.lastUsedFrame, moved.priority, moved.pinned);
            }
        };

        rekey(prefetchPool);
        rekey(loadedSectorPool);
    }

    void WorldSectorServiceImpl::executePrefetchEvictions(const std::vector<uint64_t>& evicted)
    {
        for (const uint64_t key : evicted)
        {
            const uint8_t gridIndex = world::gridIndexFromRegistrationId(key);
            if (gridIndex >= gridCount())
                continue;
            // handleSectorPrefetchDrop, NOT handleSectorUnload: a prefetched sector never
            // activated, so publishing SectorDeactivated would tear down terrain it never
            // pulled. It also cancels an in-flight read, which is what makes evicting a pinned
            // -> unpinned reservation safe. The sector returns to Unloaded and handleSectorLoad
            // falls back to a cold file read if it is activated before the ring re-caches it.
            handleSectorPrefetchDrop(gridIndex, world::sectorCoordFromRegistrationId(key));
        }
    }

    void WorldSectorServiceImpl::executeHlodEvictions(
        const std::vector<world::HLODCellCoord>& evicted)
    {
        for (const auto& cell : evicted)
        {
            releaseHLODProxy(cell);
            // MANDATORY, and the difference between this and a streamer-driven unload:
            // HLODStreamer claims a cell in loadedProxies the moment it emits the load action
            // and only releases the claim when IT decides to unload. An eviction it did not ask
            // for would leave the claim standing and the cell blank for the rest of the session.
            hlodStreamer.forgetProxy(cell);
        }
    }

    bool WorldSectorServiceImpl::admitLoadedSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        if (loadedSectorPool.unlimited())
            return true; // 0 = unlimited: the guardrail is off and this is a pure pass-through

        const uint64_t key = world::sectorRegistrationId(gridIndex, coord);
        // Already counted - a Prefetched or Prefetching sector being promoted, or a re-emit for
        // one still mid-activation. Nothing new is becoming resident, so nothing to charge.
        if (loadedSectorPool.contains(key))
            return true;

        loadedEvictionScratch.clear();
        const auto admission = loadedSectorPool.admit(
            key, /*cost=*/1, streamingFrame,
            sectorPoolPriority(gridIndex, coord, frameStreamingSources), loadedEvictionScratch);
        executeLoadedSectorEvictions(loadedEvictionScratch);

        if (admission == PrefetchPool::Admission::Refused)
            return false;

        // Pinned until the entities actually exist. If handleSectorLoad then takes one of its
        // early returns and no activation ever happens, refreshStreamingPools drops this entry
        // on the next frame when it finds the sector still Unloaded - which is why none of those
        // early returns needs a release of its own.
        loadedSectorPool.setPinned(key, true);
        return true;
    }

    void WorldSectorServiceImpl::executeLoadedSectorEvictions(const std::vector<uint64_t>& evicted)
    {
        for (const uint64_t key : evicted)
        {
            const uint8_t gridIndex = world::gridIndexFromRegistrationId(key);
            if (gridIndex >= gridCount())
                continue;
            const world::SectorCoord coord = world::sectorCoordFromRegistrationId(key);
            // VK-1845: the pool has dropped the entry already. The sector stays, over the budget, until it is saved.
            if (keepEditedSector(gridIndex, coord))
            {
                loadedSectorPool.put(key, /*cost=*/1, streamingFrame,
                                     sectorPoolPriority(gridIndex, coord, frameStreamingSources), /*pinned=*/true);
                continue;
            }
            // The NORMAL unload path, notifications and all - this sector really did activate.
            handleSectorUnload(gridIndex, coord);
        }
    }

    bool WorldSectorServiceImpl::keepEditedSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        if (gameplaySession)
            return false;
        auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector || sector->state != world::SectorState::Loaded || !sectorContentEdited(gridIndex, *sector))
            return false;
        sector->dirty = true;
        return true;
    }

    resource::LoadHint WorldSectorServiceImpl::sectorLoadHint(uint8_t gridIndex,
                                                               const world::SectorCoord& coord,
                                                               resource::LoadImportance importance,
                                                               float hintPriority) const
    {
        resource::LoadHint hint;
        hint.worldPosition = sectorCenterWorld(gridIndex, coord);
        hint.importance = importance;
        hint.priority = hintPriority;
        hint.sectorId = world::sectorRegistrationId(gridIndex, coord);
        return hint;
    }

    bool WorldSectorServiceImpl::submitSectorLoad(uint8_t gridIndex,
                                                   const world::SectorCoord& coord,
                                                   resource::LoadImportance importance,
                                                   float hintPriority,
                                                   uint64_t estimatedBytes,
                                                   bool holdsPrefetchReservation,
                                                   std::string debugName,
                                                   std::function<AsyncSectorLoadResult()> work)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto slot = std::make_shared<SectorLoadSlot>();

        // Track the future FIRST. When the JobSystem is uninitialised (Tests.exe) the scheduler
        // runs executeLoad inline inside submit(), so the slot can already be fulfilled by the
        // time submit() returns - launch() must have taken the future before that.
        if (!runtime.pendingAsyncLoads.launch(coord, slot->getFuture()))
            return false;

        auto cancellation = resource::CancellationToken::create();
        runtime.sectorRequests[coord] =
            PendingSectorRequest{slot, cancellation, holdsPrefetchReservation};

        resource::LoadRequest request;
        request.guid = sectorLoadGuid(gridIndex, coord);
        request.hint = sectorLoadHint(gridIndex, coord, importance, hintPriority);
        request.assetType = resource::AssetType::WorldSector;
        request.estimatedBytes = estimatedBytes;
        request.debugName = std::move(debugName);
        request.cancellation = cancellation;
        // `slot` is captured by VALUE here on purpose: this lambda holds the ONLY strong
        // reference. Every way the scheduler can drop the request without running us - queue-full
        // rejection, priority eviction, the cancelled-pending sweep in update() - destroys the
        // lambda and lets ~AsyncResultSlot resolve the future, so poll()/drain() never see a
        // broken promise.
        request.executeLoad = [slot, cancellation, work = std::move(work)]()
        {
            // ResourceLoadScheduler::shutdown() moves pending lambdas out and runs them directly,
            // bypassing the dispatch-time cancellation check - without this a teardown would pay
            // for a full sector read on the calling thread.
            if (cancellation->isCancelled())
            {
                slot->fulfil(AsyncSectorLoadResult{}); // abandoned by default
                return;
            }
            AsyncSectorLoadResult result = work();
            result.abandoned = false; // it ran; success now means what it says
            slot->fulfil(std::move(result));
        };

        resource::ResourceLoadScheduler::instance().submit(std::move(request));
        return true;
    }

    void WorldSectorServiceImpl::releaseSectorRequest(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto it = runtime.sectorRequests.find(coord);
        if (it == runtime.sectorRequests.end())
            return;

        // VK-1600: the caller (pollAsyncSectorLoads) decides what happens to the pool entry -
        // a landed prefetch keeps it and resizes to the real byte count, a failed one drops it -
        // so releasing the REQUEST must not touch the reservation. Only the paths that abandon
        // the read outright (below) hand it back here.
        runtime.sectorRequests.erase(it);
    }

    void WorldSectorServiceImpl::cancelSectorRequest(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto it = runtime.sectorRequests.find(coord);
        if (it != runtime.sectorRequests.end())
        {
            it->second.cancellation->cancel();
            // Resolve the future NOW rather than waiting for the scheduler to notice. A request
            // still sitting in the scheduler's pending map has no worker behind it, so a later
            // AsyncLoadQueue::drain() would block on it forever. fulfil() is idempotent, so a
            // worker already running concurrently simply loses the race harmlessly.
            if (auto slot = it->second.slot.lock())
            {
                slot->fulfil(AsyncSectorLoadResult{}); // abandoned by default
            }
            // VK-1600: the read is gone, so its pinned reservation must go with it or those
            // bytes are occupied for the lifetime of the world. Safe to call unconditionally:
            // remove() on an absent key is a no-op, and a blob that already landed is dropped by
            // dropPrefetchedBlob on the same rail.
            if (it->second.holdsPrefetchReservation)
                prefetchPool.remove(world::sectorRegistrationId(gridIndex, coord));
            runtime.sectorRequests.erase(it);
        }

        // The future is resolved, so nothing waits for it. Left in the queue it would refuse the next read (VK-1953).
        runtime.pendingAsyncLoads.forget(coord);
    }

    void WorldSectorServiceImpl::drainSectorLoads()
    {
        // Every outstanding request must be resolved BEFORE AsyncLoadQueue::drain(), which blocks
        // on future.get() for each tracked entry. Loads already executing on a worker still
        // complete normally (exactly as the old std::async drain did); the ones this unblocks are
        // those the scheduler has not dispatched yet, which would otherwise never satisfy their
        // promise and would hang the main thread.
        //
        // VK-1599: EVERY grid. This is only called when the world itself is changing underneath -
        // load, create, clear, play/stop - and a request left in flight on any grid would land in
        // a later poll and be attributed to the new world's sector at the same coord.
        for (auto& grid : grids)
        {
            for (auto& [coord, request] : grid->sectorRequests)
            {
                request.cancellation->cancel();
                if (auto slot = request.slot.lock())
                {
                    slot->fulfil(AsyncSectorLoadResult{}); // abandoned by default
                }
            }
            grid->sectorRequests.clear();

            grid->pendingAsyncLoads.drain();
        }

        // VK-1600: every in-flight reservation just died with its request.
        // clearStreamingResidency - which every caller of this also calls - wipes the pool
        // wholesale, but it is not guaranteed to run AFTER us, so drop the reservations here
        // rather than rely on call order.
        prefetchPool.clear();
    }

    void WorldSectorServiceImpl::submitHlodLoad(const world::HLODCellCoord& cell,
                                                 const std::string& filePath,
                                                 const glm::vec3& cellCenter)
    {
        if (hlodProxyManager.getProxy(cell) != nullptr)
            return; // already resident

        auto slot = std::make_shared<HlodLoadSlot>();
        if (!pendingHlodLoads.launch(cell, slot->getFuture()))
            return;

        auto cancellation = resource::CancellationToken::create();
        hlodRequests[cell] = PendingHlodRequest{slot, cancellation};

        resource::LoadRequest request;
        request.guid = asset::AssetGUID::fromValue(hlodGuidValue(cell));
        request.hint.worldPosition = cellCenter;
        request.hint.importance = resource::LoadImportance::Low;
        request.hint.priority = kHlodProxyBias;
        request.assetType = resource::AssetType::WorldSector;
        // HLODFileHeader carries no total size and nothing caches .vfHLOD headers, so any
        // estimate would cost a second read. 0 means "undeterminable -> ungated by design",
        // the same convention ResourceLoadEstimate uses for an unknown size.
        request.estimatedBytes = 0;
        request.debugName = hlodDebugName(cell);
        request.cancellation = cancellation;
        request.executeLoad = [slot, cancellation, filePath]()
        {
            AsyncHlodLoadResult result;
            if (cancellation->isCancelled())
            {
                slot->fulfil(std::move(result)); // abandoned by default
                return;
            }
            result.abandoned = false;
            result.success = world::HLODSerialization::load(filePath, result.data);
            slot->fulfil(std::move(result));
        };

        resource::ResourceLoadScheduler::instance().submit(std::move(request));
    }

    void WorldSectorServiceImpl::cancelHlodRequest(const world::HLODCellCoord& cell)
    {
        auto it = hlodRequests.find(cell);
        if (it != hlodRequests.end())
        {
            it->second.cancellation->cancel();
            if (auto slot = it->second.slot.lock())
            {
                slot->fulfil(AsyncHlodLoadResult{}); // abandoned by default
            }
            hlodRequests.erase(it);
        }

        pendingHlodLoads.forget(cell);
    }

    bool WorldSectorServiceImpl::isHlodSuccessorPending(const world::HLODCellCoord& cell) const
    {
        const auto* tier = findHLODTier(cell.tier);
        if (!tier)
            return false;

        const world::SectorCoord first = world::cellOriginSector(cell, *tier);
        const int32_t size = world::effectiveCellSize(*tier);
        for (int32_t i = 0; i < size * size; ++i)
        {
            const world::SectorCoord coord(first.x + i % size, first.z + i / size);
            const auto* sector = primaryRuntime().manager.getSector(coord);
            if (sector && sector->state == world::SectorState::Loading)
                return true;

            for (const auto& other : worldDefinition.hlodConfig.tiers)
            {
                const world::HLODCellCoord next = world::sectorToCell(coord, other);
                // The streamer's claim tells the successor from another proxy that has to go, and from `cell` itself.
                if (!hlodStreamer.getLoadedProxies().contains(next))
                    continue;
                const auto* proxy = hlodProxyManager.getProxy(next);
                if (hlodRequests.contains(next) || (proxy && (proxy->state == world::HLODProxyState::Loading ||
                                                              proxy->state == world::HLODProxyState::FadingIn)))
                    return true;
            }
        }
        return false;
    }

    void WorldSectorServiceImpl::releaseHLODProxy(const world::HLODCellCoord& cell)
    {
        // VK-1600: the single destroy path, so the single place the budget comes back. Note it
        // deliberately does NOT call hlodStreamer.forgetProxy - a streamer-driven unload has
        // already dropped the claim, and re-dropping it is harmless but misleading. The
        // budget-driven path adds that call itself, in executeHlodEvictions.
        hlodProxyPool.remove(cell);

        // VK-1594: destroy the entities AND free the GPU geometry. Unlike a normal mesh there is
        // no .vfMesh to re-stream from, so MeshStreamManager pins in-memory meshes and the release
        // has to be explicit - the per-frame unrequestMesh sweep will never reclaim it.
        std::string meshKey;
        if (const auto* proxy = hlodProxyManager.getProxy(cell))
            meshKey = proxy->meshKey;

        hlodProxyManager.unloadProxy(cell, *sceneGraph);

        if (!meshKey.empty())
        {
            ::events::render::hlodmesh::ReleaseHLODMeshCommand relCmd;
            relCmd.meshKey = meshKey;
            try
            {
                ::events::EventDispatcher::instance().execute(relCmd);
            }
            catch (const std::exception&)
            {
                // No handler outside the Editor - nothing was ever registered, so nothing to free.
            }
        }
    }

    void WorldSectorServiceImpl::pollAsyncHlodLoads()
    {
        const auto retryLater = [this](const world::HLODCellCoord& cell)
        {
            hlodStreamer.forgetProxy(cell);
            hlodRetryAt[cell] = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        };

        pendingHlodLoads.poll([&](const world::HLODCellCoord& cell, AsyncHlodLoadResult result)
        {
            hlodRequests.erase(cell);

            if (!result.success)
            {
                // HLODStreamer claims a cell in loadedProxies the moment it emits the load action
                // and never re-emits, so a dropped or failed read would lose this proxy for the
                // rest of the session. forgetProxy releases the claim.
                if (result.abandoned)
                {
                    hlodStreamer.forgetProxy(cell);
                    return;
                }
                vfLogError("HLOD proxy load failed for cell [{},{},T{}]",
                           cell.x, cell.z, static_cast<int>(cell.tier));
                retryLater(cell);
                return;
            }

            // Only the Editor registers HLODMeshServiceImpl. Elsewhere the streamer keeps its claim: nothing will ever
            // draw this proxy, and without the claim a shipped game would read the file again in every frame.
            if (!::events::EventDispatcher::instance()
                     .hasCommandHandler<::events::render::hlodmesh::RegisterHLODMeshCommand>())
            {
                return;
            }

            // VK-1594: push the geometry to the GPU before handing the data to the proxy manager.
            // The command borrows `result.data` for the duration of a synchronous dispatch, so it
            // has to happen before the move below. The mesh key is the .vfHLOD path, which is what
            // the proxy entity's MeshComponent will resolve to.
            const auto* tierConfig = findHLODTier(cell.tier);
            const std::string meshKey = tierConfig ? resolveHLODCellPath(cell, *tierConfig) : std::string{};

            // VK-1600: charge the proxy against the HLOD budget BEFORE it reaches the GPU.
            // Proxy geometry is a pinned in-memory mesh with no .vfMesh behind it, so the
            // renderer's ordinary eviction sweep can never reclaim it - this pool is the only
            // bound on a densely baked world.
            const uint64_t proxyBytes = result.data.geometryBytes();

            hlodEvictionScratch.clear();
            const auto admission = hlodProxyPool.admit(
                cell, proxyBytes, streamingFrame, hlodPoolPriority(cell, frameStreamingSources),
                hlodEvictionScratch);
            executeHlodEvictions(hlodEvictionScratch);

            if (admission == HlodProxyPool::Admission::Refused)
            {
                // Same shape as the !registered path below: release the streamer's claim so the
                // cell is reconsidered once the camera makes it worth more than a resident one.
                retryLater(cell);
                return;
            }

            bool registered = false;
            if (!meshKey.empty())
            {
                ::events::render::hlodmesh::RegisterHLODMeshCommand regCmd;
                regCmd.meshKey = meshKey;
                regCmd.data = &result.data;
                try
                {
                    registered = ::events::EventDispatcher::instance().execute(regCmd);
                }
                catch (const std::exception&)
                {
                    // Degrade to "no HLOD geometry" rather than taking down the streaming update.
                    registered = false;
                }
            }

            if (!registered)
            {
                // No GPU-driven renderer, no room (or a corrupt bake): spawning an entity whose
                // MeshComponent resolves to nothing would just add an invisible, uncullable
                // object, so drop the cell and let the streamer re-emit it later.
                // VK-1600: nothing became resident, so hand the budget back too.
                hlodProxyPool.remove(cell);
                retryLater(cell);
                return;
            }

            hlodProxyManager.loadProxyFromData(cell, meshKey, std::move(result.data));
        });
    }

    void WorldSectorServiceImpl::drainHlodLoads()
    {
        for (auto& [cell, request] : hlodRequests)
        {
            request.cancellation->cancel();
            if (auto slot = request.slot.lock())
            {
                slot->fulfil(AsyncHlodLoadResult{}); // abandoned by default
            }
            // drain() below discards results without running the poll callback, so release the
            // streamer's claim here instead - HLODStreamer inserts a cell into loadedProxies at
            // emit time and would never re-emit an abandoned one.
            hlodStreamer.forgetProxy(cell);
        }
        hlodRequests.clear();

        pendingHlodLoads.drain();
    }

    void WorldSectorServiceImpl::dropPrefetchedBlob(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        // VK-1600: unconditional, and BEFORE the blob lookup. The pool entry outlives the blob
        // in one direction (a reservation exists while the read is still in flight, with no blob
        // yet), so an early return on "no blob" would strand it.
        prefetchPool.remove(world::sectorRegistrationId(gridIndex, coord));

        auto& runtime = gridRuntime(gridIndex);
        auto it = runtime.prefetchedBlobs.find(coord);
        if (it == runtime.prefetchedBlobs.end())
            return;
        runtime.prefetchedBytes -= it->second.size();
        runtime.prefetchedBlobs.erase(it);
    }

    void WorldSectorServiceImpl::clearStreamingResidency()
    {
        // VK-1599: every grid, same argument as drainSectorLoads - blobs are keyed on a bare
        // SectorCoord within a grid, and this only runs when the world is changing underneath.
        for (auto& grid : grids)
        {
            grid->prefetchedBlobs.clear();
            grid->prefetchedBytes = 0;
        }

        // VK-1600: renamed from clearPrefetchedBlobs and widened to "nothing sector-shaped is
        // resident any more". Every one of its six call sites force-resets sector state, so the
        // loaded-sector pool is stale in exactly the same breath as the blob cache - keeping them
        // in one function is what makes it impossible to reset one and forget the other. Both
        // pools span every grid, so each is cleared once.
        //
        // The HLOD proxy pool is deliberately NOT here: proxies survive a play/edit mode change
        // by design (see the drainSectorLoads comment on that branch), so it is cleared only
        // where the proxies themselves are destroyed, in unloadWorld.
        prefetchPool.clear();
        loadedSectorPool.clear();

        // VK-1600 review: the sources describe where the player was in the world that is going
        // away. update() rebuilds them before anything reads them, so this is belt and braces -
        // but leaving the previous world's camera in a member that four admission sites rank
        // against is exactly the kind of thing that survives a later reordering.
        frameStreamingSources.clear();
    }

    void WorldSectorServiceImpl::pollAsyncSectorLoads()
    {
        // VK-1591: a prefetch promoted to Activated mid-flight needs its parse hop launched, but
        // AsyncLoadQueue::poll keeps using its iterator after the callback returns and launch()
        // inserts into the same map. Collect here, drain after poll() finishes.
        std::vector<world::SectorCoord> promotedPrefetches;

        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            auto& runtime = gridRuntime(gridIndex);
            promotedPrefetches.clear();

            runtime.pendingAsyncLoads.poll([this, gridIndex, &runtime, &promotedPrefetches](
                                               const world::SectorCoord& coord,
                                               AsyncSectorLoadResult result)
            {
                releaseSectorRequest(gridIndex, coord);

                auto* sector = runtime.manager.getSector(coord);

                // VK-1600: every way out of this callback that does NOT end with resident bytes
                // has to hand the pinned reservation back, or those bytes stay charged against
                // the global budget forever. Collected here rather than repeated at each early
                // return, which is exactly how the old two-counter accounting drifted.
                const bool keepsReservation =
                    sector != nullptr && !result.abandoned && result.success;
                if (result.wasPrefetch && !keepsReservation)
                    prefetchPool.remove(world::sectorRegistrationId(gridIndex, coord));

                if (!sector)
                    return;

                // VK-1592: the scheduler dropped this request before it ever ran (queue eviction,
                // scheduler shutdown). Not an error - rewind and let the streamer re-emit.
                if (result.abandoned)
                {
                    rewindSectorLoad(gridIndex, *sector);
                    vfLogDebug("Sector ({},{}) on grid {} load abandoned by the scheduler; will retry",
                               coord.x, coord.z, static_cast<int>(gridIndex));
                    return;
                }

                if (!result.success)
                {
                    vfLogError("Async sector {} failed for ({},{}) on grid {}: {}",
                               result.wasPrefetch ? "prefetch" : "load", coord.x, coord.z,
                               static_cast<int>(gridIndex), sector->filePath);
                    rewindSectorLoad(gridIndex, *sector);
                    noteFailedSectorLoad(gridIndex, coord);
                    return;
                }

                if (result.wasPrefetch)
                {
                    // Bytes only. entityUUIDs is NOT populated and no
                    // SectorDataLayerLoadedNotification is published - a prefetched sector has no
                    // entities and its data layers are not live yet. Both happen in
                    // finalizeSectorLoad, on activation.
                    const uint64_t landedBytes = result.prefetchBytes.size();

                    // Drop the BLOB only - not the pool entry, which is this read's reservation
                    // and simply changes from an estimate to the real thing below. Dropping the
                    // blob first keeps prefetchedBytes exact: assigning over an existing entry
                    // would leak its bytes out of the running total.
                    auto existing = runtime.prefetchedBlobs.find(coord);
                    if (existing != runtime.prefetchedBlobs.end())
                    {
                        runtime.prefetchedBytes -= existing->second.size();
                        runtime.prefetchedBlobs.erase(existing);
                    }
                    runtime.prefetchedBytes += landedBytes;
                    runtime.prefetchedBlobs[coord] = std::move(result.prefetchBytes);

                    // VK-1600: the header size was only ever an estimate of the read; correct it
                    // to what actually arrived, and unpin now that there is a payload eviction
                    // could genuinely reclaim.
                    const uint64_t poolKey = world::sectorRegistrationId(gridIndex, coord);
                    prefetchPool.resize(poolKey, landedBytes);
                    prefetchPool.setPinned(poolKey, false);

                    if (sector->state == world::SectorState::Loading)
                        promotedPrefetches.push_back(coord); // promoted while the read was in flight
                    else
                        sector->state = world::SectorState::Prefetched;
                    return;
                }

                finalizeSectorLoad(gridIndex, coord, result.entityData, result.dataLayers);
            });

            for (const auto& coord : promotedPrefetches)
                launchParseFromCachedBlob(gridIndex, coord);
        }
    }

    void WorldSectorServiceImpl::finalizeSectorLoad(uint8_t gridIndex,
                                                     const world::SectorCoord& coord,
                                                     std::vector<nlohmann::json>& entityData,
                                                     world::SectorDataLayers& dataLayers)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto* sector = runtime.manager.getSector(coord);
        if (!sector)
            return;

        runtime.failedLoads.erase(coord);
        runtime.unreadableSectors.erase(coord);
        const bool editing = !gameplaySession && !playRestorePending;
        if (editing)
            noteStaleCopies(gridIndex, coord, entityData);
        dropStaleCopies(gridIndex, coord, entityData); // VK-1953
        if (editing) // VK-1845
        {
            incompleteSectors.erase(world::sectorRegistrationId(gridIndex, coord));
            rememberFileEntities(gridIndex, coord, entityData);
            std::erase_if(unreadCopies, [&](const auto& item)
                          { return item.second.first == gridIndex && item.second.second == coord; });
        }

        // VK-1600: this sector is now resident whichever route it took - the streamer's gated
        // path, or the ungated explicit loadSector(). put() rather than admit() because the
        // decision is already made: an explicit load is not asking permission, it is stating a
        // fact the count has to reflect, and it simply becomes a legal victim later if the
        // budget is tight. Tracked even when the budget is unlimited so that switching the
        // guardrail on mid-session starts from an honest count rather than zero.
        //
        // Still PINNED: the sector stays Loading until its entities have all been spawned
        // (checked in update()), and tearing one down mid-spawn would publish a deactivation for
        // notifications the activation has not finished sending. refreshStreamingPools unpins it
        // once the state reaches Loaded, and re-pins if it is dirty or editor-held.
        loadedSectorPool.put(world::sectorRegistrationId(gridIndex, coord), /*cost=*/1,
                             streamingFrame,
                             sectorPoolPriority(gridIndex, coord, frameStreamingSources),
                             /*pinned=*/true);

        // Merge file layers under any in-memory ones: layers written at runtime
        // (e.g. fog-of-war) survive unload on the sector struct and are newer
        // than what the file holds.
        //
        // VK-1596: the merge also reports whether anything resident is NOT in the file - see the
        // dirty assignment at the end of this function.
        const bool unsavedLayers = world::mergeSectorDataLayers(sector->dataLayers, dataLayers);
        publishDataLayersLoaded(gridIndex, *sector);

        // What stayed alive through the unload (dynamic and always-loaded entities).
        const std::vector<uint64_t> retained = std::exchange(sector->entityUUIDs, {});
        std::vector<std::pair<std::string, nlohmann::json>> entityNamesAndJson;
        entityNamesAndJson.reserve(entityData.size());
        for (auto& data : entityData)
        {
            if (data.contains("uuid") && data["uuid"].is_number_unsigned())
            {
                sector->entityUUIDs.push_back(data["uuid"].get<uint64_t>());
            }
            std::string name = fileEntityName(data);
            entityNamesAndJson.emplace_back(std::move(name), std::move(data));
        }

        entityLoader.queueSectorLoadFromData(gridIndex, coord, entityNamesAndJson);

        // VK-1845: one that is still mapped here but not in the file was never saved. Off the list, no save would
        // ever write it.
        bool unsavedEntities = false;
        if (!gameplaySession)
        {
            for (const uint64_t uuid : retained)
            {
                if (scene::EntityRegistry::findByUUID(uuid) == entt::null ||
                    !runtime.manager.hasEntitySector(uuid) || !(runtime.manager.getEntitySector(uuid) == coord) ||
                    std::ranges::find(sector->entityUUIDs, uuid) != sector->entityUUIDs.end())
                    continue;
                sector->entityUUIDs.push_back(uuid);
                unsavedEntities = true;
            }
        }

        // State stays Loading until all entities are processed (checked in update())
        //
        // VK-1596: normally "just loaded from disk - nothing to save", but NOT when the merge above
        // preserved a resident layer the file does not hold (or holds with different bytes). An
        // explicit UnloadSectorCommand from the grid bypasses the streamer's dirty guard, so
        // create-layer -> unload -> reload used to land here with the layer still resident and the
        // dirty flag cleared - after which Save World skipped the sector and the layer was never
        // written. Play mode still must never dirty: that would pin the sector against unload.
        // VK-1845: nor when an entity that stayed alive is missing from the file.
        sector->dirty = (unsavedLayers || unsavedEntities) && !gameplaySession;
    }

    void WorldSectorServiceImpl::publishDataLayersLoaded(uint8_t gridIndex, const world::WorldSector& sector)
    {
        for (const auto& [layerName, bytes] : sector.dataLayers)
        {
            ::events::world::SectorDataLayerLoadedNotification notif;
            notif.gridIndex = gridIndex;
            notif.coord = sector.coord;
            notif.layerName = layerName;
            ::events::EventDispatcher::instance().publish(notif);
        }
    }

    void WorldSectorServiceImpl::rescanEntityReferences()
    {
        // VK-1590: entities already in the scene when world mode is entered never pass through
        // the sector spawn path, so the PostLoad hook never sees them. Sweep the whole registry
        // once so a main-scene entity referencing a streamed one heals the same way. Idempotent:
        // addPendingReference dedups and applyReference just rewrites the same handle.
        auto& registry = scene::EntityRegistry::getRegistry();

        std::vector<world::PendingReference> refs;
        world::SectorRefFieldRegistry::collectAllReferences(registry, refs);
        if (refs.empty())
            return;

        std::vector<uint64_t> liveTargets;
        liveTargets.reserve(refs.size());
        for (const auto& ref : refs)
        {
            referenceResolver.addPendingReference(ref.sourceUUID, ref.targetUUID, ref.type);
            if (scene::EntityRegistry::findByUUID(ref.targetUUID) != entt::null)
            {
                liveTargets.push_back(ref.targetUUID);
            }
        }

        if (!liveTargets.empty())
        {
            referenceResolver.onSectorLoaded(liveTargets);
        }
        world::SectorRefFieldRegistry::applyResolvedReferences(registry, referenceResolver);
    }

    void WorldSectorServiceImpl::handleSectorUnload(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        auto& runtime = gridRuntime(gridIndex);
        auto* sector = runtime.manager.getSector(coord);
        if (!sector)
            return;

        // Cancel any in-flight async file I/O for this sector. VK-1592: a request still queued in
        // the scheduler is dropped outright; one already executing runs to completion and nobody
        // reads its result.
        cancelSectorRequest(gridIndex, coord);
        // VK-1591: and drop any prefetch blob. A sector reaching this path was activated, so its
        // blob was already consumed by launchParseFromCachedBlob — but a promotion that failed
        // mid-flight can leave one behind, and a stale blob would resurrect old content.
        dropPrefetchedBlob(gridIndex, coord);
        // VK-1600: it stops occupying a loaded-sector slot the moment the teardown starts, not
        // when the last entity is destroyed - the streamer must be able to activate a nearer
        // sector on the very next frame. Also the release side of a budget-driven eviction,
        // which reaches this function through executeLoadedSectorEvictions.
        loadedSectorPool.remove(world::sectorRegistrationId(gridIndex, coord));
        if (!gameplaySession)
            incompleteSectors.erase(world::sectorRegistrationId(gridIndex, coord)); // VK-1845

        sector->state = world::SectorState::Unloading;

        // Notify subsystems (e.g. terrain) that this sector is now inactive
        {
            ::events::world::SectorDeactivatedNotification notif;
            notif.gridIndex = gridIndex;
            notif.drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);
            notif.coord = coord;
            notif.sectorConfig = runtime.manager.getConfig();
            ::events::EventDispatcher::instance().publish(notif);
        }

        // Cancel any pending entity loads for this sector (prevents recreating entities after unload)
        entityLoader.cancelPendingLoads(gridIndex, coord);

        // Separate the entities to unload from those that must stay alive: dynamic ones in Play,
        // and — VK-1597 — anything pinned as not spatially loaded.
        std::vector<uint64_t> staticUUIDs;
        std::vector<uint64_t> retainedUUIDs;
        const auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity sceneRoot = sceneGraph->GetRoot().getHandle();

        for (uint64_t uuid : sector->entityUUIDs)
        {
            bool retain = false;
            auto ent = scene::EntityRegistry::findByUUID(uuid);
            if (ent != entt::null)
            {
                // VK-1845: it was put under another entity, in Play by a script: it stays and goes with that one.
                const auto* parent = registry.try_get<components::ParentComponent>(ent);
                if (parent && parent->parent != sceneRoot)
                    continue;

                // In Edit an entity is alive only while its sector is loaded (VK-1950). Alive without it, it could be
                // edited and saved a second time (VK-1948).
                scene::Entity sceneEntity(ent);
                if (gameplaySession && sceneEntity.hasComponent<components::TransformComponent>())
                {
                    retain = !sceneEntity.getComponent<components::TransformComponent>().isStatic;
                }

                // VK-1597: the guarantee behind the whole feature, enforced at the one point where
                // it could be violated. A pinned entity can still be listed here - a .vfsector
                // written before it was pinned lists it, and reconcileAlwaysLoadedEntities does not
                // run until the next Save World - so destroying it on that word alone would be
                // exactly the bug the flag exists to prevent. VK-1845: the same for an entity that
                // became a camera or a UI canvas after it was assigned.
                retain = retain || world::neverStreams(world::readEntityStreamingTraits(sceneEntity));
            }

            if (retain)
                retainedUUIDs.push_back(uuid);
            else
                staticUUIDs.push_back(uuid);
        }

        queueEntityUnload(gridIndex, coord, staticUUIDs);

        // Clear the sector's entity list, then re-add the entities that stayed alive so they
        // remain tracked
        sector->entityUUIDs = retainedUUIDs;
        sector->state = world::SectorState::Unloaded;

        ::events::world::SectorUnloadedNotification notif;
        notif.gridIndex = gridIndex;
        notif.drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);
        notif.coord = coord;
        notif.sectorConfig = runtime.manager.getConfig();
        ::events::EventDispatcher::instance().publish(notif);
    }

    void WorldSectorServiceImpl::queueEntityUnload(uint8_t gridIndex, const world::SectorCoord& coord,
                                                   const std::vector<uint64_t>& uuids)
    {
        // VK-1590: expand through nested children — a reference may point at, or be held by, a
        // sub-entity that never appears in the root-keyed entityUUIDs list.
        const std::vector<uint64_t> unloadedSubtree = expandLiveUUIDs(uuids);
        referenceResolver.onSectorUnloaded(unloadedSubtree);   // targets leaving -> demote to pending
        referenceResolver.removeReferencesFrom(unloadedSubtree); // sources leaving -> drop entirely
        if (!gameplaySession)
            unloadingSubtrees.insert(unloadedSubtree.begin(), unloadedSubtree.end());

        // NOTE: the ROOT list, deliberately. sceneGraph.removeEntity already takes the whole
        // subtree, so queueing the expanded set would try to destroy children twice.
        entityLoader.queueSectorUnload(gridIndex, coord, uuids);
    }

    void WorldSectorServiceImpl::finishEntityUnloads()
    {
        // update() does the unloads first, and they use up this budget.
        entityLoader.update(*sceneGraph, static_cast<int>(entityLoader.pendingUnloadCount()));
        if (!gameplaySession)
            unloadingSubtrees.clear();
    }

    void WorldSectorServiceImpl::keepTakenOut(entt::entity moved)
    {
        if (unloadingSubtrees.empty())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        const auto isOneOf = [&](const std::unordered_set<uint64_t>& uuids, entt::entity entity)
        {
            const auto* uuidComp = registry.valid(entity) ? registry.try_get<components::UUIDComponent>(entity) : nullptr;
            return uuidComp && uuids.contains(uuidComp->id.getValue());
        };
        const auto* parent = registry.try_get<components::ParentComponent>(moved);
        if (parent && isOneOf(unloadingSubtrees, parent->parent))
            return; // it still goes, with the same parent or with another one

        std::unordered_set<uint64_t> waiting;
        for (const auto& unload : entityLoader.getPendingUnloads())
            waiting.insert(unload.uuid);
        const auto keep = [&](const auto& self, entt::entity entity) -> void
        {
            if (!registry.valid(entity) || isOneOf(waiting, entity))
                return; // one that waits itself goes from wherever it hangs
            if (const auto* uuidComp = registry.try_get<components::UUIDComponent>(entity))
                unloadingSubtrees.erase(uuidComp->id.getValue());
            if (const auto* children = registry.try_get<components::ChildrenComponent>(entity))
            {
                for (const entt::entity child : children->children)
                    self(self, child);
            }
        };
        keep(keep, moved);
    }

    void WorldSectorServiceImpl::releaseArrivals(entt::entity leavingRoot)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto isLeaving = [&](entt::entity entity)
        {
            const auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
            return uuidComp && unloadingSubtrees.contains(uuidComp->id.getValue());
        };
        // A repartition destroys entities too, without an unload that began earlier.
        if (!registry.valid(leavingRoot) || !isLeaving(leavingRoot))
            return;

        std::vector<entt::entity> arrivals;
        const auto collect = [&](const auto& self, entt::entity parent) -> void
        {
            const auto* children = registry.try_get<components::ChildrenComponent>(parent);
            if (!children)
                return;
            for (const entt::entity child : children->children)
            {
                if (!registry.valid(child) || registry.all_of<components::UIListItemComponent>(child))
                    continue; // a list view makes its items itself, at any time
                if (isLeaving(child))
                    self(self, child);
                else
                    arrivals.push_back(child);
            }
        };
        collect(collect, leavingRoot);

        scene::Entity sceneRoot = sceneGraph->GetRoot();
        for (const entt::entity arrival : arrivals)
        {
            scene::Entity entity(arrival);
            const glm::mat4 drawn = scene::composeWorldMatrix(registry, arrival);
            ::events::scene::EntityReparentedNotification notif;
            notif.entity = internal::toHandle(arrival);
            notif.oldParent = internal::toHandle(registry.get<components::ParentComponent>(arrival).parent);
            notif.newParent = internal::toHandle(sceneRoot.getHandle());
            if (!sceneGraph->moveEntity(entity, sceneRoot, -1))
                continue;

            if (auto* transform = registry.try_get<components::TransformComponent>(arrival))
            {
                const glm::mat4 local =
                    glm::inverse(scene::composeWorldMatrix(registry, sceneRoot.getHandle())) * drawn;
                const math::DecomposedTransform placed = math::decomposeMatrix(local);
                // On a socket, rotation and scale are offsets from the socket, and only the position is its own.
                const auto* socket = registry.try_get<components::SocketAttachmentComponent>(arrival);
                const bool onSocket = socket && socket->isActive && socket->cachedSocketIndex >= 0;
                if (math::isFinite(placed.position))
                    transform->position = placed.position;
                if (!onSocket && math::isFinite(placed.rotation) && math::isFinite(placed.scale))
                {
                    transform->rotation = placed.rotation;
                    transform->scale = placed.scale;
                }
            }
            ::events::EventDispatcher::instance().publish(notif); // queues it for its sector

            const uint64_t uuid = entity.getUUID().getValue();
            vfLogWarning("[WorldSector] Entity '{}' was put under '{}' while that one was unloaded with its sector. It "
                         "stays in the scene, without a parent.",
                         entity.getName(), scene::Entity(leavingRoot).getName());

            const auto home = resolveEntityAssignment(entity);
            std::lock_guard lock(pendingAssignmentsMutex);
            const auto waiting = std::ranges::find(pendingAssignments, uuid, &PendingSectorAssignment::uuid);
            if (waiting == pendingAssignments.end() || !home.isSpatial())
                continue;
            // The user has just unloaded the ground it may stand on, so the drain must not load that again.
            waiting->lastGrid = home.gridIndex;
            waiting->lastCoord = home.coord;
            waiting->loadAttempts = kMaxSectorLoadAttempts + 1;
        }
    }

    void WorldSectorServiceImpl::onTransformChanged(uint64_t uuid, const glm::vec3& newPosition)
    {
        // VK-1599: an entity belongs to exactly one grid, and only that grid's manager buckets it.
        // Its grid never changes on a move - a grid change is a StreamingPolicyComponent edit,
        // handled by onStreamingPolicyChanged - so resolve the owning grid and stay on it.
        const uint8_t gridIndex = findEntityGrid(uuid);
        if (gridIndex >= gridCount())
            return;

        auto& manager = gridRuntime(gridIndex).manager;
        const world::SectorCoord oldCoord = manager.getEntitySector(uuid);
        const world::SectorCoord newCoord = manager.worldPositionToSectorCoord(newPosition);

        if (oldCoord == newCoord)
        {
            // Edit-mode moves within a sector must still mark it for save — otherwise
            // Save World skips the clean sector and silently drops the edit.
            // Play-mode motion must NOT dirty: dirty sectors are never auto-unloaded
            // by the streamer, so a wandering entity would pin its sector forever.
            if (!gameplaySession)
            {
                if (auto* sector = manager.getSector(oldCoord))
                    sector->dirty = true;
            }
            return;
        }

        // Play never saves, and must not dirty either sector, for the reason above (VK-1866: it
        // dirtied both, which pinned them for the session).
        if (gameplaySession)
        {
            moveSectorEntryKeepingDirty(manager, oldCoord, manager, newCoord, uuid);
            return;
        }

        manager.removeEntityFromSector(uuid, oldCoord);

        // VK-1846: dirtying a sector whose file was never read would make Save World overwrite that
        // file with only this entity. Load it first.
        if (canReceiveEntity(gridIndex, newCoord))
            assignToResidentSector(gridIndex, newCoord, uuid);
        else
            queueSectorAssignment(uuid);
    }

    void WorldSectorServiceImpl::moveSectorEntryKeepingDirty(world::WorldSectorManager& fromManager,
                                                              const world::SectorCoord& from,
                                                              world::WorldSectorManager& toManager,
                                                              const world::SectorCoord& to, uint64_t uuid)
    {
        const auto* fromBefore = fromManager.getSector(from);
        const auto* toBefore = toManager.getSector(to);
        const bool fromDirty = fromBefore && fromBefore->dirty;
        const bool toDirty = toBefore && toBefore->dirty;

        fromManager.removeEntityFromSector(uuid, from);
        toManager.assignEntityToSector(uuid, to);

        if (auto* sector = fromManager.getSector(from))
            sector->dirty = fromDirty;
        if (auto* sector = toManager.getSector(to))
            sector->dirty = toDirty;
    }

    void WorldSectorServiceImpl::adoptLiveEntity(uint64_t uuid, uint8_t gridIndex,
                                                 const world::SectorCoord& coord)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
        auto& manager = gridRuntime(gridIndex).manager;
        auto* sector = manager.getSector(coord);
        if (entity == entt::null || !sector)
            return;

        // Root children only, as in drainPendingSectorAssignments.
        const auto* parent = registry.try_get<components::ParentComponent>(entity);
        if (!parent)
            return;
        if (parent->parent != sceneGraph->GetRoot().getHandle())
        {
            // VK-1845: a child by now, saved inside its root. This sector's file still has it as an entity of its own,
            // so the next Save World writes the file without it.
            std::erase(sector->entityUUIDs, uuid);
            if (!gameplaySession)
                sector->dirty = true;
            return;
        }

        // An always-loaded one stays listed: reconcileAlwaysLoadedEntities strips it at Save World.
        const auto assignment = resolveEntityAssignment(scene::Entity(entity));
        if (!assignment.isSpatial())
            return;

        const uint8_t mappedGrid = findEntityGrid(uuid);
        if (mappedGrid < gridCount())
        {
            // It stayed alive through an unload or Play entry and is still mapped.
            const auto& mappedManager = gridRuntime(mappedGrid).manager;
            const world::SectorCoord mappedCoord = mappedManager.getEntitySector(uuid);
            if (mappedGrid == gridIndex && mappedCoord == coord)
                return;

            // It moved away while this sector was out of memory. Only the list entry goes:
            // removeEntityFromSector would drop the mapping to its real sector too. The file is stale,
            // but it is rewritten only when the sector that has the entity now can be saved.
            std::erase(sector->entityUUIDs, uuid);
            if (!gameplaySession && canReceiveEntity(mappedGrid, mappedCoord))
                sector->dirty = true;
            return;
        }

        const bool staysHere = assignment.gridIndex == gridIndex && assignment.coord == coord;
        if (staysHere || gameplaySession)
        {
            moveSectorEntryKeepingDirty(manager, coord, gridRuntime(assignment.gridIndex).manager,
                                        assignment.coord, uuid);
            return;
        }

        // Moved in the editor before its sector loaded: migrate it as onTransformChanged does.
        manager.removeEntityFromSector(uuid, coord);
        if (canReceiveEntity(assignment.gridIndex, assignment.coord))
            assignToResidentSector(assignment.gridIndex, assignment.coord, uuid);
        else
            queueSectorAssignment(uuid);
    }

    void WorldSectorServiceImpl::queueSectorAssignment(const EntityHandle& entity)
    {
        if (!worldMode || gameplaySession)
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity handle = internal::fromHandle(entity);
        if (!registry.valid(handle))
            return;

        if (const auto* uuidComp = registry.try_get<components::UUIDComponent>(handle))
            queueSectorAssignment(uuidComp->id.getValue());
    }

    void WorldSectorServiceImpl::queueSectorAssignment(uint64_t uuid)
    {
        if (!worldMode || gameplaySession)
            return;

        std::lock_guard lock(pendingAssignmentsMutex);
        const bool queued = std::any_of(pendingAssignments.begin(), pendingAssignments.end(),
                                        [uuid](const PendingSectorAssignment& p) { return p.uuid == uuid; });
        if (!queued)
        {
            PendingSectorAssignment pending;
            pending.uuid = uuid;
            pendingAssignments.push_back(pending);
        }
    }

    void WorldSectorServiceImpl::queueRootEntities()
    {
        if (!worldMode || gameplaySession)
            return;

        const auto& registry = scene::EntityRegistry::getRegistry();
        const auto* children = registry.try_get<components::ChildrenComponent>(sceneGraph->GetRoot().getHandle());
        if (!children)
            return;

        // No search for one that is queued already: loadWorld has just emptied the queue, and a scene has many roots.
        std::lock_guard lock(pendingAssignmentsMutex);
        for (const entt::entity child : children->children)
        {
            const auto* uuidComp = registry.valid(child) ? registry.try_get<components::UUIDComponent>(child) : nullptr;
            if (!uuidComp)
                continue;
            PendingSectorAssignment pending;
            pending.uuid = uuidComp->id.getValue();
            pending.cameWithScene = true;
            pendingAssignments.push_back(pending);

            const std::vector<uint64_t> subtree = expandLiveUUIDs({pending.uuid});
            sceneFileEntities.insert(subtree.begin(), subtree.end());

            // It may be moved, put under another entity or deleted before the file of its sector is read.
            const auto assignment = resolveEntityAssignment(scene::Entity(child));
            if (!assignment.isSpatial() ||
                !worldDefinition.grid(assignment.gridIndex).sectorFilePaths.contains(assignment.coord))
                continue;
            for (const uint64_t uuid : subtree)
                unreadCopies[uuid] = {assignment.gridIndex, assignment.coord};
        }
    }

    void WorldSectorServiceImpl::stashPendingSectorAssignments()
    {
        std::lock_guard lock(pendingAssignmentsMutex);
        for (const auto& pending : pendingAssignments)
            unsavedSectorEntities.insert(pending.uuid);
        pendingAssignments.clear();
    }

    void WorldSectorServiceImpl::clearPendingSectorAssignments()
    {
        std::lock_guard lock(pendingAssignmentsMutex);
        pendingAssignments.clear();
        unsavedSectorEntities.clear();
    }

    size_t WorldSectorServiceImpl::pendingSectorAssignmentCount()
    {
        std::lock_guard lock(pendingAssignmentsMutex);
        return pendingAssignments.size();
    }

    void WorldSectorServiceImpl::assignToResidentSector(uint8_t gridIndex, const world::SectorCoord& coord,
                                                         uint64_t uuid)
    {
        auto& runtime = gridRuntime(gridIndex);

        // Remove first: a loading sector lists every UUID of its file before it maps them, and
        // assignEntityToSector pushes unconditionally.
        runtime.manager.removeEntityFromSector(uuid, coord);
        runtime.manager.assignEntityToSector(uuid, coord);
        unsavedSectorEntities.insert(uuid);

        auto* sector = runtime.manager.getSector(coord);
        if (sector->state != world::SectorState::Loaded)
        {
            // No file yet, so its live entities are all there is of it (as in createWorld).
            sector->state = world::SectorState::Loaded;
            runtime.streamer.setEnabled(true); // reseed: the streamer did not load this one
        }
    }

    void WorldSectorServiceImpl::leaveListedSector(uint64_t uuid)
    {
        // One that was always loaded when its sector was read is listed there, but not mapped (adoptLiveEntity). Now that it
        // streams, the old sector would save it a second time, and take it along when it unloads.
        const auto saved = savedEntities.find(uuid);
        if (saved == savedEntities.end() || !saved->second.inFile)
            return;
        auto* sector = gridRuntime(saved->second.gridIndex).manager.getSector(saved->second.coord);
        if (sector && world::canMigrateEntity(*sector) && std::erase(sector->entityUUIDs, uuid) > 0)
            sector->dirty = true;
    }

    void WorldSectorServiceImpl::drainPendingSectorAssignments()
    {
        if (!worldMode || gameplaySession)
            return;

        // Taken out of the lock: loadSector below publishes notifications.
        std::vector<PendingSectorAssignment> work;
        {
            std::lock_guard lock(pendingAssignmentsMutex);
            if (pendingAssignments.empty())
                return;
            work.swap(pendingAssignments);
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity root = sceneGraph->GetRoot().getHandle();
        std::vector<PendingSectorAssignment> waiting;

        for (auto& pending : work)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(pending.uuid);
            if (entity == entt::null)
                continue;

            // Root children only, the rule createWorld follows: a nested entity is saved inside its
            // root, so a sector entry of its own would spawn it twice.
            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            if (!parent || parent->parent != root)
                continue;

            if (findEntityGrid(pending.uuid) < gridCount())
                continue; // assigned by another route meanwhile

            const auto assignment = resolveEntityAssignment(scene::Entity(entity));
            if (!assignment.isSpatial())
                continue;

            leaveListedSector(pending.uuid);
            const auto* sector = gridRuntime(assignment.gridIndex).manager.getSector(assignment.coord);

            if (canReceiveEntity(assignment.gridIndex, assignment.coord))
            {
                assignToResidentSector(assignment.gridIndex, assignment.coord, pending.uuid);
                continue;
            }

            // The sector has a file that is not in memory. Load it, but only once the entity stayed
            // in it for two drains: a gizmo drag must not load every sector it crosses.
            const bool settled = pending.lastGrid == assignment.gridIndex &&
                                 pending.lastCoord == assignment.coord;
            if (!settled)
            {
                pending.lastGrid = assignment.gridIndex;
                pending.lastCoord = assignment.coord;
                pending.loadAttempts = 0;
            }
            else if (sector->state == world::SectorState::Loaded)
            {
                // VK-1845: loaded, but incomplete. Only the user can read it again: that gives up its edits.
                if (pending.loadAttempts <= kMaxSectorLoadAttempts)
                {
                    vfLogWarning("[WorldSector] An entity of sector ({},{}) on grid {} could not be read, so the sector "
                                 "cannot be saved, and entity {} does not join it. It stays in the scene and joins once "
                                 "the sector was loaded again without an error.",
                                 assignment.coord.x, assignment.coord.z,
                                 static_cast<int>(assignment.gridIndex), pending.uuid);
                    pending.loadAttempts = kMaxSectorLoadAttempts + 1;
                }
            }
            else if (sector->state != world::SectorState::Loading &&
                     pending.loadAttempts <= kMaxSectorLoadAttempts)
            {
                // VK-1845: handleSectorLoad, because loadSector forgets the failures, and with them the streamer's
                // reason to leave the sector alone.
                if (pending.loadAttempts < kMaxSectorLoadAttempts &&
                    !gridRuntime(assignment.gridIndex).unreadableSectors.contains(assignment.coord))
                {
                    handleSectorLoad(assignment.gridIndex, assignment.coord);
                }
                else
                {
                    pending.loadAttempts = kMaxSectorLoadAttempts;
                    vfLogWarning("[WorldSector] Sector ({},{}) on grid {} could not be loaded, so entity {} is not "
                                 "part of it yet. It stays in the scene and joins the sector once that loads.",
                                 assignment.coord.x, assignment.coord.z,
                                 static_cast<int>(assignment.gridIndex), pending.uuid);
                }
                ++pending.loadAttempts;
            }
            waiting.push_back(pending);
        }

        if (!waiting.empty())
        {
            std::lock_guard lock(pendingAssignmentsMutex);
            pendingAssignments.insert(pendingAssignments.end(), waiting.begin(), waiting.end());
        }
    }

    void WorldSectorServiceImpl::onRootEntityDeleted(uint64_t uuid, entt::entity entity)
    {
        noteDeletedCopy(uuid, entity);
        entityLoader.forget(uuid);
        unloadingSubtrees.erase(uuid); // after an undo, no file has a good copy of it

        // Published for the whole subtree; only roots have a sector entry.
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto* parent = registry.try_get<components::ParentComponent>(entity);
        if (!parent || parent->parent != sceneGraph->GetRoot().getHandle())
            return;

        {
            std::lock_guard lock(pendingAssignmentsMutex);
            std::erase_if(pendingAssignments, [uuid](const PendingSectorAssignment& p) { return p.uuid == uuid; });
        }
        unsavedSectorEntities.erase(uuid);

        // By entityUUIDs rather than the entity -> sector map: a sector that is still loading, and one
        // that holds an always-loaded entity, list UUIDs that are not mapped.
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            auto& manager = gridRuntime(gridIndex).manager;
            for (const auto& coord : manager.getAllSectorCoords())
            {
                const auto* sector = manager.getSector(coord);
                if ((sector->state != world::SectorState::Loaded && sector->state != world::SectorState::Loading) ||
                    std::find(sector->entityUUIDs.begin(), sector->entityUUIDs.end(), uuid) ==
                        sector->entityUUIDs.end())
                    continue;

                manager.removeEntityFromSector(uuid, coord); // dirties the sector
            }

            // A sector that unloads has no list any more, but the map still names it. An undo would bring the entity back
            // into that sector without a list entry, and no file would get it.
            if (manager.hasEntitySector(uuid))
            {
                const world::SectorCoord coord = manager.getEntitySector(uuid);
                auto* sector = manager.getSector(coord);
                const bool wasDirty = sector && sector->dirty;
                manager.removeEntityFromSector(uuid, coord);
                if (sector)
                    sector->dirty = wasDirty;
            }
        }
    }

    void WorldSectorServiceImpl::onEntityReparented(entt::entity entity, entt::entity newParent)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
        if (!uuidComp)
            return;
        const uint64_t uuid = uuidComp->id.getValue();
        const entt::entity sceneRoot = sceneGraph->GetRoot().getHandle();
        keepTakenOut(entity);

        if (newParent == sceneRoot)
        {
            queueSectorAssignment(uuid); // the drain skips one that has a sector already
            return;
        }

        const uint8_t gridIndex = findEntityGrid(uuid);
        if (gridIndex >= gridCount())
        {
            leaveListedSector(uuid);
            return;
        }

        // The new root's save writes it. Left in its sector's list, it would be written there too and come back twice.
        auto& manager = gridRuntime(gridIndex).manager;
        const world::SectorCoord coord = manager.getEntitySector(uuid);
        const auto* before = manager.getSector(coord);
        const bool wasDirty = before && before->dirty;
        const bool resident = before && world::canMigrateEntity(*before);
        manager.removeEntityFromSector(uuid, coord);
        unsavedSectorEntities.erase(uuid);
        if (!resident)
        {
            // Its file is not in memory, so no save may replace it. reconcileAlwaysLoadedEntities cleans up once it is.
            if (auto* sector = manager.getSector(coord))
                sector->dirty = wasDirty;
        }
    }

    entt::entity WorldSectorServiceImpl::rootEntityOf(entt::entity entity) const
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity sceneRoot = sceneGraph->GetRoot().getHandle();
        entt::entity top = entity;
        for (const auto* parent = registry.try_get<components::ParentComponent>(top);
             parent && registry.valid(parent->parent) && parent->parent != sceneRoot;
             parent = registry.try_get<components::ParentComponent>(top))
            top = parent->parent;
        return top;
    }

    bool WorldSectorServiceImpl::isInScene(entt::entity entity) const
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        const auto* parent = registry.try_get<components::ParentComponent>(rootEntityOf(entity));
        return parent && parent->parent == sceneGraph->GetRoot().getHandle() &&
               !scene::isInEditorSandbox(registry, entity);
    }

    uint8_t WorldSectorServiceImpl::findEntityGrid(uint64_t uuid) const
    {
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            if (gridRuntime(gridIndex).manager.hasEntitySector(uuid))
                return gridIndex;
        }
        return world::kMaxGrids;
    }

    std::vector<world::SectorConfig> WorldSectorServiceImpl::gridSectorConfigs() const
    {
        std::vector<world::SectorConfig> configs;
        configs.reserve(worldDefinition.grids.size());
        for (const auto& grid : worldDefinition.grids)
            configs.push_back(grid.sectorConfig);
        return configs;
    }

    world::SectorAssignment WorldSectorServiceImpl::resolveEntityAssignment(
        const scene::Entity& entity) const
    {
        return world::resolveSectorAssignment(world::readEntityStreamingTraits(entity),
                                              gridSectorConfigs());
    }

    void WorldSectorServiceImpl::onStreamingPolicyChanged(uint64_t uuid, bool spatiallyLoaded)
    {
        // VK-1597: edit-mode only, same reason as MarkEntitySectorDirtyCommand and
        // onTransformChanged above - a dirty sector is never auto-unloaded, so migrating during
        // play would pin sectors for the rest of the session. The play->edit restore re-buckets
        // every root child through the same gate, so a flip attempted in play is honoured on stop.
        if (gameplaySession)
            return;

        // VK-1599: a policy edit can change the entity's GRID as well as its spatially-loaded
        // flag, so the entity is unbucketed from wherever it currently lives and re-resolved from
        // scratch. Doing it in that order means a grid change is just an unbucket followed by a
        // bucket, and needs no separate path.
        const uint8_t currentGrid = findEntityGrid(uuid);
        if (currentGrid < gridCount())
        {
            auto& manager = gridRuntime(currentGrid).manager;
            const world::SectorCoord coord = manager.getEntitySector(uuid);
            auto* sector = manager.getSector(coord);

            // canMigrateEntity is a DATA-LOSS guard, not a convenience check: a non-Loaded
            // sector's entityUUIDs is empty, so dirtying it would make the next Save World overwrite
            // a good .vfsector with an empty one. This is reachable: an entity stays mapped until the
            // loader destroys it, some frames after its sector was unloaded.
            if (!sector || !world::canMigrateEntity(*sector))
            {
                vfLogWarning("[WorldSector] Entity {} is mapped to sector ({},{}) on grid {}, which "
                             "is not loaded - its streaming policy will be applied on the next Save "
                             "World instead.",
                             uuid, coord.x, coord.z, static_cast<int>(currentGrid));
                return;
            }

            manager.removeEntityFromSector(uuid, coord);
            if (!spatiallyLoaded)
                return;
        }
        else if (!spatiallyLoaded)
        {
            return; // already unbucketed and staying that way
        }

        // The drain re-derives the assignment: the entity may have been moved while it was pinned
        // (TransformChangedNotification ignores entities with no sector), and its grid may have just
        // changed. VK-1845: it also knows what a direct assignment got wrong here: nested entities,
        // sectors without a file and sectors whose file is not in memory.
        queueSectorAssignment(uuid);
    }

    void WorldSectorServiceImpl::reconcileAlwaysLoadedEntities()
    {
        // VK-1599: (grid, uuid, coord). An entity is only ever bucketed on one grid, but the sweep
        // has to visit every grid to find it.
        struct PendingRemoval
        {
            uint8_t gridIndex;
            uint64_t uuid;
            world::SectorCoord coord;
            // False: the scene file has it from now on, or it became a child and is saved inside its root (VK-1845).
            bool changesGrid;
        };
        std::vector<PendingRemoval> toRemove;

        const auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity sceneRoot = sceneGraph->GetRoot().getHandle();

        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
            {
                // Loaded only. An Unloaded/Prefetched sector's entityUUIDs is not authoritative,
                // and resolving it against the registry would "find" nothing and drop real
                // entities.
                if (!world::canMigrateEntity(sector))
                    return;

                for (uint64_t uuid : sector.entityUUIDs)
                {
                    auto entity = scene::EntityRegistry::findByUUID(uuid);
                    if (entity == entt::null)
                        continue;

                    const scene::Entity sceneEntity(entity);
                    const auto traits = world::readEntityStreamingTraits(sceneEntity);
                    const auto* parent = registry.try_get<components::ParentComponent>(entity);

                    // Three reasons to pull an entity out of this sector: it is a child of another
                    // entity by now, it never streams (pinned always-loaded, or a camera or UI canvas
                    // by now), or VK-1599 moved it onto a different grid and the sector file it was
                    // written into still lists it.
                    if ((parent && parent->parent != sceneRoot) || world::neverStreams(traits))
                        toRemove.push_back({gridIndex, uuid, sector.coord, false});
                    else if (worldDefinition.clampGridIndex(traits.gridIndex) != gridIndex)
                        toRemove.push_back({gridIndex, uuid, sector.coord, true});
                }
            });
        }

        // Deduplicate on uuid rather than on hasEntitySector: a pinned entity spawned from a stale
        // .vfsector is deliberately never registered in entityToSector (see the setOnEntityLoaded
        // gate), so a hasEntitySector check would skip exactly the entries this pass exists to
        // clean up. removeEntityFromSector erases every occurrence, which is what makes the second
        // visit of a duplicated uuid a harmless no-op.
        std::unordered_set<uint64_t> handled;
        for (const auto& pending : toRemove)
        {
            if (!handled.insert(pending.uuid).second)
                continue;

            gridRuntime(pending.gridIndex).manager.removeEntityFromSector(pending.uuid, pending.coord);

            if (!pending.changesGrid)
                continue;

            // A grid change is a move, not a migration out of the world - re-bucket it on the grid
            // it now names so Save World writes it into that grid's sector set.
            auto entity = scene::EntityRegistry::findByUUID(pending.uuid);
            if (entity == entt::null)
                continue;

            const scene::Entity sceneEntity(entity);
            const auto assignment = resolveEntityAssignment(sceneEntity);
            if (!assignment.isSpatial())
                continue;

            // VK-1845: as in onTransformChanged. A sector whose file is not in memory is loaded first.
            if (canReceiveEntity(assignment.gridIndex, assignment.coord))
                assignToResidentSector(assignment.gridIndex, assignment.coord, pending.uuid);
            else
                queueSectorAssignment(pending.uuid);
        }
    }

    WorldSectorServiceImpl::CameraPose WorldSectorServiceImpl::streamingOrigin() const
    {
        CameraPose origin; // no direction for a point of a test and for the editor viewport, which sends only a position
        if (testStreamingCentre)
            origin.position = *testStreamingCentre;
        else if (gameplaySession)
            origin = getPrimaryCameraPose();
        else
            origin.position = cachedCameraPos;
        return origin;
    }

    bool WorldSectorServiceImpl::streamingOriginMoved() const
    {
        const glm::vec3 now = streamingOrigin().position;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            const auto& manager = gridRuntime(gridIndex).manager;
            if (!(manager.worldPositionToSectorCoord(now) == manager.worldPositionToSectorCoord(lastStreamingOrigin)))
                return true;
        }
        return false;
    }

    WorldSectorServiceImpl::CameraPose WorldSectorServiceImpl::getPrimaryCameraPose() const
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        CameraPose pose;
        pose.position = cachedCameraPos;

        auto primaryCameraOpt = dispatcher.query(::events::scene::GetPrimaryCameraQuery{});
        if (!primaryCameraOpt.has_value())
            return pose;

        ::events::scene::GetWorldTransformQuery transformQuery;
        transformQuery.entity = *primaryCameraOpt;
        auto transformOpt = dispatcher.query(transformQuery);
        if (transformOpt.has_value())
        {
            pose.position = transformOpt->position;
            // From the view, not from the angles above: a decomposed yaw past 90 comes back as (180, 180 - yaw, 180),
            // which would mirror the direction.
            if (const auto* camera = scene::EntityRegistry::getRegistry().try_get<components::CameraComponent>(
                    internal::fromHandle(*primaryCameraOpt)))
                pose.forward = math::forwardFromWorldMatrix(glm::inverse(camera->viewMatrix));
        }

        return pose;
    }

    void WorldSectorServiceImpl::updateStreamingSourceVelocities(
        std::vector<world::StreamingSource>& sources, float deltaTime)
    {
        sourceVelocityScratch.clear();

        // Two updates inside one clock tick give a dt of a few hundred nanoseconds, which turns a
        // one-unit drift into a velocity of millions. The streamer clamps the resulting offset to
        // the outer ring, so the symptom is not a blow-up but something subtler and worse: the
        // prediction silently pins at maximum range while the source is barely moving. A frame
        // shorter than 10us is a clock artefact, not motion.
        constexpr float kMinDeltaTime = 1e-5f;

        for (auto& source : sources)
        {
            auto it = lastSourcePositionsForVelocity.find(source.id);
            if (it != lastSourcePositionsForVelocity.end() && deltaTime > kMinDeltaTime)
            {
                // No teleport guard here on purpose: a jump produces an absurd velocity, and
                // SectorStreamer discards it on exactly the frames it classifies as a jump. One
                // guard, in the layer that has CPU tests.
                source.velocity = (source.position - it->second) / deltaTime;
            }
            else
            {
                source.velocity = glm::vec3(0.0f);
            }

            sourceVelocityScratch[source.id] = source.position;
        }

        // Swap rather than erase-missing: an unregistered source is simply absent from the
        // scratch map, so it drops out without a sweep and re-registering starts clean.
        lastSourcePositionsForVelocity.swap(sourceVelocityScratch);
    }

    void WorldSectorServiceImpl::drawDebugSectors() const
    {
        if (!debugDrawSectors)
            return;

        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();

        // VK-1599: every grid draws its own boxes at its own cell size. Overlapping outlines are
        // exactly the point - seeing a coarse landmark grid and a fine clutter grid on top of each
        // other is what "Show Sector Bounds" is for once a world has more than one.
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
        const float sectorSize = gridRuntime(gridIndex).manager.getConfig().sectorWorldSize;

        gridRuntime(gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
        {
            float cx = (static_cast<float>(sector.coord.x) + 0.5f) * sectorSize;
            float cz = (static_cast<float>(sector.coord.z) + 0.5f) * sectorSize;

            // Compute Y bounds from entity positions in this sector
            float yMin = 0.0f;
            float yMax = 10.0f;
            bool hasEntities = false;
            for (uint64_t uuid : sector.entityUUIDs)
            {
                auto ent = scene::EntityRegistry::findByUUID(uuid);
                if (ent != entt::null && registry.any_of<components::TransformComponent>(ent))
                {
                    float y = registry.get<components::TransformComponent>(ent).position.y;
                    if (!hasEntities)
                    {
                        yMin = y;
                        yMax = y + 1.0f;
                        hasEntities = true;
                    }
                    else
                    {
                        yMin = std::min(yMin, y);
                        yMax = std::max(yMax, y + 1.0f);
                    }
                }
            }
            // Add padding
            yMin -= 1.0f;
            yMax += 1.0f;

            float boxHeight = yMax - yMin;
            float cy = (yMin + yMax) * 0.5f;
            glm::vec3 center(cx, cy, cz);
            glm::vec3 halfExtents(sectorSize * 0.5f, boxHeight * 0.5f, sectorSize * 0.5f);

            glm::vec4 color;
            switch (sector.state)
            {
            case world::SectorState::Loaded:
                color = glm::vec4(0.2f, 0.9f, 0.2f, 1.0f); // Green
                break;
            case world::SectorState::Loading:
                color = glm::vec4(0.9f, 0.9f, 0.2f, 1.0f); // Yellow
                break;
            case world::SectorState::Unloading:
                color = glm::vec4(0.9f, 0.3f, 0.3f, 1.0f); // Red
                break;
            case world::SectorState::Prefetching:
                color = glm::vec4(0.2f, 0.7f, 0.8f, 0.8f); // Dim cyan — VK-1591 bytes in flight
                break;
            case world::SectorState::Prefetched:
                color = glm::vec4(0.2f, 0.85f, 0.95f, 1.0f); // Cyan — VK-1591 bytes resident
                break;
            default:
                color = glm::vec4(0.5f, 0.5f, 0.5f, 0.6f); // Gray
                break;
            }

            ::events::debugdraw::DrawBoxCommand boxCmd;
            boxCmd.center = center;
            boxCmd.halfExtents = halfExtents;
            boxCmd.color = color;
            dispatcher.execute(boxCmd);
        });
        }
    }

} // namespace services
