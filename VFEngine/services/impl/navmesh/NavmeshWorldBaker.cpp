#include "NavmeshWorldBaker.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <format>
#include <utility>

namespace services
{
    NavmeshWorldBaker::NavmeshWorldBaker(NavmeshTileManager& tileManagerRef, WorldOps worldOps)
        : tileManager(tileManagerRef), ops(std::move(worldOps))
    {
    }

    glm::vec3 NavmeshWorldBaker::sectorCenter(const ::world::SectorCoord& coord) const
    {
        return {
            (static_cast<float>(coord.x) + 0.5f) * sectorWorldSize,
            0.0f,
            (static_cast<float>(coord.z) + 0.5f) * sectorWorldSize
        };
    }

    bool NavmeshWorldBaker::isSectorReady(const ::world::SectorCoord& coord) const
    {
        auto readiness = ops.getReadiness(coord);
        // VK-1591: deliberately Loaded ONLY. A Prefetched sector holds bytes and no entities, so
        // there is no geometry to bake against.
        return readiness.state == ::world::SectorState::Loaded &&
               !readiness.fileLoadPending && !readiness.entitySpawnsPending;
    }

    std::chrono::steady_clock::time_point NavmeshWorldBaker::now() const
    {
        return ops.now ? ops.now() : std::chrono::steady_clock::now();
    }

    bool NavmeshWorldBaker::start(const std::string& directory, const types::NavmeshBakeSettings& settings)
    {
        if (isRunning())
        {
            vfLogWarning("NavmeshWorldBaker: bake already in progress");
            return false;
        }

        sectorCoords = ops.getAllSectorCoords ? ops.getAllSectorCoords() : std::vector<::world::SectorCoord>{};
        if (sectorCoords.empty())
        {
            vfLogError("NavmeshWorldBaker: no sectors to bake (world mode required)");
            resultState = ::events::navmesh::WorldNavmeshBakeState::Failed;
            return false;
        }

        if (!tileManager.beginWorldBake(settings, directory))
        {
            resultState = ::events::navmesh::WorldNavmeshBakeState::Failed;
            return false;
        }

        // Row-major order keeps neighborhood overlap high between consecutive sectors
        std::sort(sectorCoords.begin(), sectorCoords.end(),
                  [](const ::world::SectorCoord& a, const ::world::SectorCoord& b)
                  {
                      return a.z != b.z ? a.z < b.z : a.x < b.x;
                  });

        cursor = 0;
        tilesBaked = 0;
        settleFrames = 0;
        waitFrames = 0;
        submittedTiles.clear();
        bakerLoadedSectors = std::exchange(leavingSectors, {});
        tileQueue.clear();
        currentNeighborhood.clear();
        outputDirectory = directory;

        sectorWorldSize = ops.getSectorWorldSize ? ops.getSectorWorldSize() : 128.0f;

        if (ops.registerKeepAliveSource)
            keepAliveSourceId = ops.registerKeepAliveSource(sectorCenter(sectorCoords.front()));

        resultState = ::events::navmesh::WorldNavmeshBakeState::Baking;
        state = State::LoadNeighborhood;
        vfLogInfo("NavmeshWorldBaker: starting world bake over {} sectors -> {}", sectorCoords.size(), outputDirectory);
        return true;
    }

    void NavmeshWorldBaker::cancel()
    {
        if (!isRunning())
            return;
        finish(::events::navmesh::WorldNavmeshBakeState::Cancelled, false, "World navmesh bake cancelled");
    }

    void NavmeshWorldBaker::abandon(const std::string& reason, bool sourcesAreGone)
    {
        leavingSectors.clear();
        bakerLoadedSectors.clear();
        if (sourcesAreGone)
            keepAliveSourceId = 0; // else finish() unregisters it
        if (isRunning())
            finish(::events::navmesh::WorldNavmeshBakeState::Cancelled, false, reason);
    }

    void NavmeshWorldBaker::releaseLeavingSectors()
    {
        std::erase_if(leavingSectors, [this](const ::world::SectorCoord& coord)
        {
            const auto readiness = ops.getReadiness(coord);
            if (readiness.state == ::world::SectorState::Loading || readiness.fileLoadPending ||
                readiness.entitySpawnsPending)
                return false; // asked again in the next frame
            if (readiness.state == ::world::SectorState::Loaded && ops.unloadSector && !ops.unloadSector(coord))
                vfLogInfo("NavmeshWorldBaker: sector ({}, {}) stays loaded", coord.x, coord.z);
            return true;
        });
    }

    void NavmeshWorldBaker::update()
    {
        releaseLeavingSectors();

        switch (state)
        {
        case State::Idle: return;
        case State::LoadNeighborhood: stepLoadNeighborhood(); break;
        case State::WaitReady: stepWaitReady(); break;
        case State::BakeTiles: stepBakeTiles(); break;
        case State::WaitTileBakes: stepWaitTileBakes(); break;
        case State::AdvanceSector: stepAdvanceSector(); break;
        case State::Commit: stepCommit(); break;
        }
    }

    void NavmeshWorldBaker::stepLoadNeighborhood()
    {
        if (cursor >= sectorCoords.size())
        {
            state = State::Commit;
            return;
        }

        const auto& coord = sectorCoords[cursor];

        if (keepAliveSourceId != 0 && ops.updateKeepAliveSource)
            ops.updateKeepAliveSource(keepAliveSourceId, sectorCenter(coord));

        // Border tiles overlap adjacent sectors, so their geometry must be present
        currentNeighborhood.clear();
        for (int dz = -1; dz <= 1; ++dz)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                ::world::SectorCoord neighbor{coord.x + dx, coord.z + dz};
                if (ops.sectorExists && !ops.sectorExists(neighbor))
                    continue;

                currentNeighborhood.push_back(neighbor);

                auto readiness = ops.getReadiness(neighbor);
                if (readiness.state == ::world::SectorState::Loaded ||
                    readiness.state == ::world::SectorState::Loading)
                    continue; // already (being) loaded by the world streamer
                // VK-1591: a Prefetched neighbour deliberately falls through to loadSector(),
                // which now activates from the cached bytes — a free speed-up, no change needed.

                if (ops.loadSector && ops.loadSector(neighbor))
                    bakerLoadedSectors.insert(neighbor);
            }
        }

        settleFrames = 0;
        waitFrames = 0;
        readySectors = 0;
        lastProgress = now();
        state = State::WaitReady;
    }

    void NavmeshWorldBaker::stepWaitReady()
    {
        const auto isReady = [this](const ::world::SectorCoord& coord) { return isSectorReady(coord); };
        const auto readyNow = static_cast<size_t>(std::ranges::count_if(currentNeighborhood, isReady));

        if (readyNow == currentNeighborhood.size())
        {
            // Terrain tiles activate off sector notifications a frame later —
            // give them a couple of frames before collecting geometry
            if (++settleFrames >= SETTLE_FRAMES)
            {
                buildTileQueueForSector(sectorCoords[cursor]);
                state = State::BakeTiles;
            }
            return;
        }

        settleFrames = 0;
        ++waitFrames;
        if (readyNow > readySectors)
        {
            waitFrames = 0;
            lastProgress = now();
        }
        readySectors = readyNow;

        if (waitFrames >= MIN_WAIT_FRAMES && now() - lastProgress >= MAX_WAIT)
        {
            // Without it the navmesh would have a hole that nothing fills later.
            const auto missing = *std::ranges::find_if_not(currentNeighborhood, isReady);
            finish(::events::navmesh::WorldNavmeshBakeState::Failed, false,
                   std::format("Sector ({}, {}) did not load (see the log)", missing.x, missing.z));
        }
    }

    void NavmeshWorldBaker::buildTileQueueForSector(const ::world::SectorCoord& coord)
    {
        glm::vec3 boundsMin(static_cast<float>(coord.x) * sectorWorldSize, -1000.0f,
                            static_cast<float>(coord.z) * sectorWorldSize);
        glm::vec3 boundsMax(static_cast<float>(coord.x + 1) * sectorWorldSize, 1000.0f,
                            static_cast<float>(coord.z + 1) * sectorWorldSize);

        for (const auto& tile : tileManager.computeWorldBakeTiles(boundsMin, boundsMax))
        {
            // Border tiles span two sectors — bake each exactly once
            if (submittedTiles.insert(tile).second)
                tileQueue.push_back(tile);
        }
    }

    void NavmeshWorldBaker::stepBakeTiles()
    {
        int submitted = 0;
        while (!tileQueue.empty() && submitted < MAX_BAKE_SUBMITS_PER_FRAME &&
               tileManager.getPendingWorldBakeCount() < MAX_PENDING_BAKES)
        {
            auto tile = tileQueue.front();
            tileQueue.pop_front();

            // false = no geometry in this tile, nothing to bake (or no readable ground, see stepWaitTileBakes)
            if (tileManager.submitWorldBakeTile(tile))
            {
                ++tilesBaked;
                ++submitted;
            }
        }

        if (tileQueue.empty())
            state = State::WaitTileBakes;
    }

    void NavmeshWorldBaker::stepWaitTileBakes()
    {
        // Completions are polled by NavmeshServiceImpl::update each frame
        if (tileManager.getPendingWorldBakeCount() > 0)
            return;

        // The rest of a navmesh that has a hole is not worth baking.
        if (const std::string problem = tileManager.getWorldBakeProblem(); !problem.empty())
            finish(::events::navmesh::WorldNavmeshBakeState::Failed, false, problem);
        else
            state = State::AdvanceSector;
    }

    void NavmeshWorldBaker::stepAdvanceSector()
    {
        ++cursor;

        // Drop baker-loaded sectors the next neighborhood doesn't need
        std::unordered_set<::world::SectorCoord, ::world::SectorCoordHash> needed;
        if (cursor < sectorCoords.size())
        {
            const auto& next = sectorCoords[cursor];
            for (int dz = -1; dz <= 1; ++dz)
                for (int dx = -1; dx <= 1; ++dx)
                    needed.insert({next.x + dx, next.z + dz});
        }

        for (auto it = bakerLoadedSectors.begin(); it != bakerLoadedSectors.end();)
        {
            if (!needed.count(*it))
            {
                leavingSectors.insert(*it);
                it = bakerLoadedSectors.erase(it);
            }
            else
            {
                ++it;
            }
        }
        releaseLeavingSectors();

        state = State::LoadNeighborhood;
    }

    void NavmeshWorldBaker::stepCommit()
    {
        if (const std::string problem = tileManager.commitWorldBake(); !problem.empty())
            finish(::events::navmesh::WorldNavmeshBakeState::Failed, false, problem);
        else
            finish(::events::navmesh::WorldNavmeshBakeState::Complete, true, "World navmesh bake complete");
    }

    void NavmeshWorldBaker::finish(::events::navmesh::WorldNavmeshBakeState result, bool success,
                                    const std::string& message)
    {
        if (keepAliveSourceId != 0 && ops.unregisterKeepAliveSource)
        {
            ops.unregisterKeepAliveSource(keepAliveSourceId);
            keepAliveSourceId = 0;
        }

        leavingSectors.merge(bakerLoadedSectors);
        bakerLoadedSectors.clear();
        releaseLeavingSectors();
        tileQueue.clear();
        currentNeighborhood.clear();

        resultState = result;
        state = State::Idle;

        if (result == ::events::navmesh::WorldNavmeshBakeState::Failed)
            vfLogError("NavmeshWorldBaker: {} ({} tiles)", message, tilesBaked);
        else
            vfLogInfo("NavmeshWorldBaker: {} ({} tiles)", message, tilesBaked);
        if (!success)
            tileManager.endWorldBake(); // the old navmesh stays
        if (onComplete)
            onComplete(success, message, outputDirectory);
    }

    ::events::navmesh::WorldNavmeshBakeProgress NavmeshWorldBaker::getProgress() const
    {
        ::events::navmesh::WorldNavmeshBakeProgress progress;
        progress.state = resultState;
        progress.sectorsTotal = static_cast<int>(sectorCoords.size());
        progress.sectorsDone = static_cast<int>(std::min(cursor, sectorCoords.size()));
        progress.tilesBaked = tilesBaked;
        if (!sectorCoords.empty())
        {
            size_t idx = std::min(cursor, sectorCoords.size() - 1);
            progress.currentSectorX = sectorCoords[idx].x;
            progress.currentSectorZ = sectorCoords[idx].z;
        }
        return progress;
    }
}
