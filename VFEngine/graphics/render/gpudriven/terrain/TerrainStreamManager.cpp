#include "TerrainStreamManager.hpp"
#include "TerrainMeshBuffer.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/CaveMeshGenerator.hpp"
#include "terrain/TerrainFileAccess.hpp"
#include "terrain/TerrainSerializer.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <chrono>
#include <future>
#include <ranges>

namespace render::gpudriven
{
    // TerrainTileStreamInfo::loadedLODMask is a uint8_t.
    static_assert(TERRAIN_LOD_LEVEL_COUNT <= 8, "loadedLODMask holds one bit per terrain LOD");

    TerrainStreamManager::TerrainStreamManager(TerrainMeshBuffer& terrainBuf,
                                               TerrainGPUAdapter& gpuAdapter)
        : terrainBuffer(terrainBuf), adapter(gpuAdapter) {}

    TerrainStreamManager::~TerrainStreamManager() { clear(); }

    void TerrainStreamManager::update(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                      const glm::vec3& cameraPosition)
    {
        // Before the early-out: a settled pass replaced nothing.
        editedTileBounds.clear();

        // Early-out: when the previous pass finished with no work left (no
        // uploads, no evictions, nothing in flight), the camera hasn't moved
        // and no tile was marked dirty, the streaming state cannot change —
        // skip the per-frame scan/sort entirely
        constexpr float cameraMoveEpsilon = 0.25f;
        if (streamingSettled && pendingLoads.empty()
            && visibleTiles.size() == lastVisibleTileCount
            && glm::length(cameraPosition - lastStreamCameraPos) < cameraMoveEpsilon
            && !hasDirtyTiles(visibleTiles))
        {
            return;
        }
        lastStreamCameraPos = cameraPosition;
        lastVisibleTileCount = visibleTiles.size();

        currentFrame++;
        stats.uploadsThisFrame = 0;
        stats.bytesUploadedThisFrame = 0;
        stats.tilesStreaming = 0;

        tileMap_.clear();
        for (auto* tile : visibleTiles)
            if (tile && tile->isVisible)
                tileMap_[{tile->coord.x, tile->coord.z}] = tile;

        loadPutOff = false;
        uploadPutOff = false;
        pollCompletions();

        std::vector<TileWithDistance> sortedTiles;
        buildSortedTileList(visibleTiles, cameraPosition, sortedTiles);
        updateFallbackLODs(sortedTiles);

        uint32_t fileReadsThisFrame = 0;
        updateGPUDirtyLODs(visibleTiles, fileReadsThisFrame);
        updateWeightMapsAndCaves(visibleTiles);
        updateDetailLODs();

        // Evictions free budget that may unblock detail uploads next pass, so a
        // pass that evicted does not count as settled
        size_t memoryBeforeEvictions = currentMemoryUsage;
        processEvictions(cameraPosition);
        updateStats();
        streamingSettled = isTerrainStreamingSettled({.uploaded = stats.uploadsThisFrame != 0,
                                                      .loadsInFlight = !pendingLoads.empty(),
                                                      .evicted = currentMemoryUsage != memoryBeforeEvictions,
                                                      .loadPutOff = loadPutOff,
                                                      .uploadPutOff = uploadPutOff});
        tileMap_.clear();
    }

    bool TerrainStreamManager::hasDirtyTiles(const std::vector<terrain::TerrainTile*>& visibleTiles) const
    {
        for (auto* tile : visibleTiles)
        {
            if (!tile) continue;
            if (tile->hasAnyGPUDirtyLOD() || tile->caveGPUDirty) return true;
            // VK-1613: the adapter owns this decision now — a layer-visibility change makes tiles
            // need a re-pack without any per-tile flag being set.
            if (adapter.needsWeightMapUpload(*tile)) return true;
        }
        return false;
    }

    void TerrainStreamManager::buildSortedTileList(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                                    const glm::vec3& cameraPosition,
                                                    std::vector<TileWithDistance>& outSorted)
    {
        outSorted.reserve(visibleTiles.size());
        for (auto* tile : visibleTiles)
        {
            if (!tile || !tile->isVisible) continue;
            glm::vec3 tileCenter = (tile->worldBounds.min + tile->worldBounds.max) * 0.5f;
            outSorted.push_back({tile, glm::length(tileCenter - cameraPosition)});
        }
        std::sort(outSorted.begin(), outSorted.end(),
                  [](const TileWithDistance& a, const TileWithDistance& b) { return a.distance < b.distance; });
    }

    bool TerrainStreamManager::uploadMissingLOD(const terrain::TerrainTile& tile, uint8_t lodLevel)
    {
        if (adapter.mayHaveRoomFor(tile.lodLevels[lodLevel]) && adapter.uploadTileAddLOD(tile, lodLevel)) return true;
        uploadPutOff = true;
        return false;
    }

    void TerrainStreamManager::updateFallbackLODs(const std::vector<TileWithDistance>& sortedTiles)
    {
        uint32_t fallbackUploads = 0;
        size_t fallbackBytes = 0;
        for (const auto& entry : sortedTiles)
        {
            auto* tile = entry.tile;
            TerrainTileKey key{tile->coord.x, tile->coord.z};
            auto infoIt = tileInfos.find(key);
            if (infoIt == tileInfos.end())
            {
                TerrainTileStreamInfo info{};
                info.key = key;  info.state = TerrainTileStreamState::NotLoaded;
                info.currentLoadedLOD = 255;  info.distanceToCamera = entry.distance;
                info.targetLOD = selectTargetLOD(entry.distance);  info.lastAccessFrame = currentFrame;
                infoIt = tileInfos.emplace(key, info).first;
            }
            else
            {
                infoIt->second.distanceToCamera = entry.distance;
                infoIt->second.targetLOD = selectTargetLOD(entry.distance);
                infoIt->second.lastAccessFrame = currentFrame;
            }
            if (adapter.needsWeightMapUpload(*tile))
                if (adapter.uploadWeightMap(*tile)) tile->weightMapGPUDirty = false;

            if (infoIt->second.hasLODLoaded(FALLBACK_LOD)) continue;
            if (fallbackUploads >= config.maxFallbackUploadsPerFrame || fallbackBytes >= config.maxFallbackBytesPerFrame) continue;
            if (tile->lodLevels[FALLBACK_LOD].isEmpty())
            {
                if (tileLoadContextProvider && pendingLoads.size() < maxFileReadsPerFrame && !hasPendingLoad(key))
                    submitAsyncLoad(key, LOD_MEMORY_ESTIMATE[FALLBACK_LOD]);
                continue;
            }
            if (uploadMissingLOD(*tile, FALLBACK_LOD))
            {
                infoIt->second.setLODLoaded(FALLBACK_LOD);
                if (infoIt->second.currentLoadedLOD == 255) infoIt->second.currentLoadedLOD = FALLBACK_LOD;
                infoIt->second.state = TerrainTileStreamState::FallbackOnly;
                size_t lodMemory = estimateLODMemory(*tile, FALLBACK_LOD);
                infoIt->second.gpuMemoryUsage += lodMemory;
                currentMemoryUsage += lodMemory;
                stats.uploadsThisFrame++;  stats.bytesUploadedThisFrame += lodMemory;
                fallbackUploads++;  fallbackBytes += lodMemory;
            }
        }
    }

    void TerrainStreamManager::updateGPUDirtyLODs(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                                   uint32_t& fileReadsThisFrame)
    {
        for (auto* tile : visibleTiles)
        {
            if (!tile || !tile->hasAnyGPUDirtyLOD()) continue;
            TerrainTileKey key{tile->coord.x, tile->coord.z};
            auto infoIt = tileInfos.find(key);

            // VK-1743: the GPU-dirty flags this loop clears are the last trace of the edit, so a
            // load already in flight must learn here that it is older than the tile's LODs.
            if (!pendingLoads.empty())
                lastEditSequence[key] = ++editSequence;

            bool residentGeometryReplaced = false;
            for (uint8_t lod = 0; lod < TERRAIN_LOD_LEVEL_COUNT; ++lod)
            {
                if (!tile->isLODGPUDirty(lod)) continue;
                if (infoIt != tileInfos.end() && infoIt->second.hasLODLoaded(lod))
                {
                    if (tile->lodLevels[lod].isEmpty())
                    {
                        if (!tileDataLoader || fileReadsThisFrame >= maxFileReadsPerFrame) continue;
                        if (!tileDataLoader(*tile, lod)) continue;
                        fileReadsThisFrame++;
                    }
                    evictTileLOD(key, lod);
                    // Evicted above whatever the upload does next: the old geometry is gone.
                    residentGeometryReplaced = true;
                    if (adapter.uploadTileAddLOD(*tile, lod))
                    {
                        auto& info = tileInfos[key];
                        info.setLODLoaded(lod);
                        size_t mem = estimateLODMemory(*tile, lod);
                        info.gpuMemoryUsage += mem;
                        currentMemoryUsage += mem;
                        stats.uploadsThisFrame++;
                        stats.bytesUploadedThisFrame += mem;
                    }
                    else uploadPutOff = true;
                }
                tile->clearLODGPUDirty(lod);
            }

            // worldBounds only grows during an edit (TerrainGrid::regenerateDirtyTiles), so it
            // covers the old shape as well as the new one.
            if (residentGeometryReplaced)
                editedTileBounds.push_back({tile->worldBounds.min, tile->worldBounds.max});
        }
    }

    void TerrainStreamManager::updateWeightMapsAndCaves(const std::vector<terrain::TerrainTile*>& visibleTiles)
    {
        for (auto* tile : visibleTiles)
        {
            if (!tile || !adapter.needsWeightMapUpload(*tile)) continue;
            if (adapter.uploadWeightMap(*tile))
                tile->weightMapGPUDirty = false;
        }
        // VK-1620: the RVT world-height plane's source data, on the same visible-tile cadence as
        // the weight map. Both predicates no-op when the plane is off, so this costs one branch per
        // visible tile in the default configuration. It runs AFTER updateGPUDirtyLODs so a sculpt
        // that re-uploaded geometry this frame gets its heights re-uploaded in the same frame.
        for (auto* tile : visibleTiles)
        {
            if (!tile || !adapter.needsHeightFieldUpload(*tile)) continue;
            if (adapter.uploadHeightField(*tile))
                tile->heightFieldGPUDirty = false;
        }
        for (auto* tile : visibleTiles)
        {
            if (!tile || !tile->caveGPUDirty) continue;
            if (tile->hasCaveData() && tile->caveData->hasCaveGeometry() && tile->caveLOD.isEmpty())
            {
                // Apron-stitch to resident neighbours so reloaded/streamed caves stay
                // crack-free at tile boundaries (matches the editing-path remesh).
                terrain::NeighborCaves nc;
                if (auto it = tileMap_.find({tile->coord.x + 1, tile->coord.z});
                    it != tileMap_.end() && it->second && it->second->hasCaveData())
                    nc.plusX = it->second->caveData.get();
                if (auto it = tileMap_.find({tile->coord.x, tile->coord.z + 1});
                    it != tileMap_.end() && it->second && it->second->hasCaveData())
                    nc.plusZ = it->second->caveData.get();
                if (auto it = tileMap_.find({tile->coord.x + 1, tile->coord.z + 1});
                    it != tileMap_.end() && it->second && it->second->hasCaveData())
                    nc.plusXZ = it->second->caveData.get();
                terrain::CaveMeshGenerator::generate(*tile, nc);
            }
            if (!tile->hasCaveGeometry() || tile->caveLOD.isEmpty())
            {
                // Cave was filled/undone away — free its GPU allocation so it stops
                // rendering (otherwise the stale mesh lingers).
                adapter.releaseCaveMesh(*tile);
                tile->caveGPUDirty = false;
                continue;
            }
            if (adapter.mayHaveRoomFor(tile->caveLOD) && adapter.uploadCaveMesh(*tile))
                tile->caveGPUDirty = false;
        }
    }

    void TerrainStreamManager::updateDetailLODs()
    {
        while (!uploadQueue.empty()) uploadQueue.pop();
        for (auto& [key, info] : tileInfos)
        {
            if (info.lastAccessFrame != currentFrame) continue;
            for (uint8_t lod = 0; lod < FALLBACK_LOD; ++lod)
                if (lod <= info.targetLOD && !info.hasLODLoaded(lod))
                    uploadQueue.push({key, lod, calculatePriority(info.distanceToCamera, lod, info.currentLoadedLOD)});
        }
        size_t bytesUploaded = 0;  uint32_t uploadsCount = 0;
        while (!uploadQueue.empty() && uploadsCount < config.maxUploadsPerFrame && bytesUploaded < config.maxBytesPerFrame)
        {
            size_t budgetUsed = currentMemoryUsage + pendingMemoryReserved;
            if (budgetUsed >= static_cast<size_t>(config.memoryBudgetBytes * config.evictionThreshold)) break;
            StreamPriorityEntry entry = uploadQueue.top();  uploadQueue.pop();
            auto tileIt = tileMap_.find(entry.key);
            if (tileIt == tileMap_.end() || !tileIt->second) continue;
            auto* tile = tileIt->second;
            auto infoIt = tileInfos.find(entry.key);
            if (infoIt == tileInfos.end() || infoIt->second.hasLODLoaded(entry.targetLOD)) continue;
            size_t lodMemory = estimateLODMemory(*tile, entry.targetLOD);
            if (currentMemoryUsage + lodMemory > config.memoryBudgetBytes) continue;
            if (tile->lodLevels[entry.targetLOD].isEmpty())
            {
                if (tileLoadContextProvider && pendingLoads.size() < maxFileReadsPerFrame && !hasPendingLoad(entry.key))
                    submitAsyncLoad(entry.key, lodMemory);
                continue;
            }
            if (uploadMissingLOD(*tile, entry.targetLOD))
            {
                infoIt->second.setLODLoaded(entry.targetLOD);
                if (entry.targetLOD < infoIt->second.currentLoadedLOD) infoIt->second.currentLoadedLOD = entry.targetLOD;
                if (infoIt->second.currentLoadedLOD == infoIt->second.targetLOD)
                    infoIt->second.state = TerrainTileStreamState::FullyLoaded;
                else { infoIt->second.state = TerrainTileStreamState::Streaming; stats.tilesStreaming++; }
                infoIt->second.gpuMemoryUsage += lodMemory;  currentMemoryUsage += lodMemory;
                bytesUploaded += lodMemory;  uploadsCount++;
                stats.uploadsThisFrame++;  stats.bytesUploadedThisFrame += lodMemory;
            }
        }
    }

    void TerrainStreamManager::updateStats()
    {
        stats.memoryUsedBytes = currentMemoryUsage;
        stats.memoryBudgetBytes = config.memoryBudgetBytes;
        stats.tilesLoaded = static_cast<uint32_t>(tileInfos.size());
        stats.fallbackTiles = 0;
        stats.fullDetailTiles = 0;
        for (const auto& [key, info] : tileInfos)
        {
            if (info.loadedLODMask == 0) continue;
            if (info.currentLoadedLOD == 0) stats.fullDetailTiles++;
            else if (info.currentLoadedLOD == TERRAIN_LOD_LEVEL_COUNT - 1) stats.fallbackTiles++;
        }
        stats.pendingAsyncLoads = static_cast<uint32_t>(pendingLoads.size());
        stats.pendingMemoryBytes = pendingMemoryReserved;
    }

    uint8_t TerrainStreamManager::selectTargetLOD(float distance) const
    {
        if (distance < 50.0f)  return 0;
        if (distance < 150.0f) return 1;
        if (distance < 300.0f) return 2;
        if (distance < 500.0f) return 3;
        if (distance < 800.0f) return 4;
        return 5;
    }

    float TerrainStreamManager::calculatePriority(float distance, uint8_t targetLOD, uint8_t currentLOD) const
    {
        float distancePriority = 1.0f / (1.0f + distance * 0.01f);
        float lodUrgency = 1.0f;
        if (currentLOD != 255 && targetLOD < currentLOD)
            lodUrgency = 2.0f + (currentLOD - targetLOD) * 0.5f;
        else if (currentLOD == 255)
            lodUrgency = 3.0f;
        return distancePriority * lodUrgency;
    }

    void TerrainStreamManager::buildEvictionCandidates(std::vector<EvictionCandidate>& candidates)
    {
        for (auto& [key, info] : tileInfos)
        {
            if (info.lastAccessFrame == currentFrame) continue;
            uint8_t maxLOD = config.keepFallbackLoaded ? FALLBACK_LOD : TERRAIN_LOD_LEVEL_COUNT;
            for (uint8_t lod = 0; lod < maxLOD; ++lod)
            {
                if (!info.hasLODLoaded(lod)) continue;
                uint64_t age = currentFrame - info.lastAccessFrame;
                float evictionScore = info.distanceToCamera * static_cast<float>(age) * (1.0f + lod * 0.25f);
                candidates.push_back({key, lod, evictionScore, LOD_MEMORY_ESTIMATE[lod]});
            }
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const EvictionCandidate& a, const EvictionCandidate& b) { return a.evictionScore > b.evictionScore; });
    }

    void TerrainStreamManager::processEvictions(const glm::vec3& cameraPosition)
    {
        if (currentMemoryUsage < config.memoryBudgetBytes * config.evictionThreshold) return;

        std::vector<EvictionCandidate> candidates;
        buildEvictionCandidates(candidates);
        size_t targetMemory = static_cast<size_t>(config.memoryBudgetBytes * 0.8f);

        for (const auto& candidate : candidates)
        {
            if (currentMemoryUsage <= targetMemory) break;
            evictTileLOD(candidate.key, candidate.lodLevel);
            cancelPendingLoadsForTile(candidate.key);
            if (tileRAMEvictor)
            {
                auto infoIt = tileInfos.find(candidate.key);
                if (infoIt != tileInfos.end() && infoIt->second.loadedLODMask == 0)
                {
                    auto tileIt = tileMap_.find(candidate.key);
                    if (tileIt != tileMap_.end() && tileIt->second)
                        tileRAMEvictor(*tileIt->second);
                }
            }
        }
    }

    void TerrainStreamManager::evictTileLOD(const TerrainTileKey& key, uint8_t lodLevel)
    {
        auto infoIt = tileInfos.find(key);
        if (infoIt == tileInfos.end()) return;

        auto& info = infoIt->second;
        if (!info.hasLODLoaded(lodLevel)) return;

        adapter.removeTileLOD(key, lodLevel);
        size_t lodMemory = LOD_MEMORY_ESTIMATE[lodLevel];
        currentMemoryUsage -= std::min(lodMemory, info.gpuMemoryUsage);
        info.gpuMemoryUsage -= std::min(lodMemory, info.gpuMemoryUsage);
        info.clearLODLoaded(lodLevel);

        if (info.loadedLODMask == 0)
        {
            info.currentLoadedLOD = kNoLoadedTerrainLOD;
            info.state = TerrainTileStreamState::NotLoaded;
        }
        else
        {
            // VK-1744: over every LOD, so a tile left with only LOD 4 or 5 reports it.
            info.currentLoadedLOD = lowestLoadedTerrainLOD(info.loadedLODMask, TERRAIN_LOD_LEVEL_COUNT);
            info.state = (info.currentLoadedLOD == FALLBACK_LOD)
                ? TerrainTileStreamState::FallbackOnly : TerrainTileStreamState::Streaming;
        }
    }

    size_t TerrainStreamManager::estimateLODMemory(const terrain::TerrainTile& tile, uint8_t lodLevel) const
    {
        if (lodLevel >= TERRAIN_LOD_LEVEL_COUNT) return 0;
        const auto& lodData = tile.lodLevels[lodLevel];
        if (lodData.isEmpty()) return LOD_MEMORY_ESTIMATE[lodLevel];
        return lodData.vertices.size() * sizeof(resource::Vertex)
             + lodData.indices.size() * sizeof(uint32_t)
             + lodData.meshlets.size() * sizeof(GPUMeshlet)
             + lodData.meshletVertices.size() * sizeof(uint32_t)
             + lodData.meshletPrimitives.size() * sizeof(uint32_t);
    }

    void TerrainStreamManager::clear()
    {
        adapter.clear();
        tileInfos.clear();
        while (!uploadQueue.empty()) uploadQueue.pop();
        pendingLoads.clear();
        pendingLoadKeys.clear();
        lastEditSequence.clear();
        pendingMemoryReserved = 0;
        currentMemoryUsage = 0;
        stats = TerrainStreamingStats{};
        streamingSettled = false;
    }

    void TerrainStreamManager::evictTile(int32_t coordX, int32_t coordZ)
    {
        streamingSettled = false;
        TerrainTileKey key{coordX, coordZ};
        cancelPendingLoadsForTile(key);
        auto infoIt = tileInfos.find(key);
        if (infoIt == tileInfos.end()) return;
        // VK-1744: every LOD. Stopping at LOD 3 left LOD 4 and 5 allocated while the stream info
        // that tracks them was erased below, so nothing ever freed them.
        for (uint8_t lod = 0; lod < TERRAIN_LOD_LEVEL_COUNT; ++lod)
            if (infoIt->second.hasLODLoaded(lod))
                evictTileLOD(key, lod);
        tileInfos.erase(infoIt);
    }

    void TerrainStreamManager::pollCompletions()
    {
        uint32_t uploadsThisPoll = 0;
        auto it = pendingLoads.begin();
        while (it != pendingLoads.end())
        {
            if (it->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                ++it;
                continue;
            }

            auto result = it->future.get();
            pendingMemoryReserved -= std::min(it->estimatedMemory, pendingMemoryReserved);
            pendingLoadKeys.erase(it->key);

            auto tileIt = tileMap_.find(result.key);
            terrain::TerrainTile* tile = (tileIt != tileMap_.end()) ? tileIt->second : nullptr;

            CompletedTerrainTileLoad load;
            load.loadSucceeded = result.success;
            load.tileResident = tile != nullptr;
            load.uploadBudgetLeft = uploadsThisPoll < config.maxUploadsPerFrame;
            load.submitEditSequence = it->submitEditSequence;
            if (auto editIt = lastEditSequence.find(result.key); editIt != lastEditSequence.end())
                load.lastEditSequence = editIt->second;
            if (tile)
            {
                load.tileHasGPUDirtyLOD = tile->hasAnyGPUDirtyLOD();
                load.tileOwesRegeneration = terrainTileOwesRegeneration(
                    tile->isDirty, tile->edgeSyncDirty, tile->dirtyLODMask);
                load.tileHasEveryLOD = std::ranges::none_of(tile->lodLevels, &terrain::TileLODData::isEmpty);
            }

            // VK-1743: a load that an edit overtook would put the file's old LODs and hole mask
            // back over the edit, so it is dropped like a failed one. A LOD it was meant to fill
            // stays empty and is requested again by the normal streaming pass.
            if (decideCompletedTerrainTileLoad(load) != CompletedTerrainTileLoadAction::Apply)
            {
                it = pendingLoads.erase(it);
                continue;
            }

            tile->lodLevels = std::move(result.lodData);
            tile->isDirty = false;
            tile->dirtyLODMask = 0;
            // As in TerrainFileCache::ensureLODsLoaded(): with the heights, the weights and holes in memory are the valid ones.
            const bool hasItsData = tile->hasHeightData();
            if (hasItsData) tile->updateWorldBounds();
            if (result.hasWeightMap && !(hasItsData && tile->hasWeightMap())) { tile->weightMap = std::move(result.weightMap); tile->weightMapGPUDirty = true; }
            if (result.hasHoleMask && !hasItsData) tile->holeMask = std::move(result.holeMask);
            if (tile->hasHoleMask()) tile->topologyDirty = true;

            for (uint8_t lod = 0; lod < TERRAIN_LOD_LEVEL_COUNT; ++lod)
            {
                if (tile->lodLevels[lod].isEmpty()) continue;
                auto infoIt = tileInfos.find(result.key);
                if (infoIt == tileInfos.end()) continue;
                const bool isReplaced = infoIt->second.hasLODLoaded(lod);
                if (isReplaced)
                    evictTileLOD(result.key, lod);
                if (isReplaced ? adapter.uploadTileAddLOD(*tile, lod) : uploadMissingLOD(*tile, lod))
                {
                    infoIt->second.setLODLoaded(lod);
                    if (lod < infoIt->second.currentLoadedLOD || infoIt->second.currentLoadedLOD == 255)
                        infoIt->second.currentLoadedLOD = lod;
                    size_t lodMemory = estimateLODMemory(*tile, lod);
                    infoIt->second.gpuMemoryUsage += lodMemory;
                    currentMemoryUsage += lodMemory;
                    stats.uploadsThisFrame++;
                    stats.bytesUploadedThisFrame += lodMemory;
                    uploadsThisPoll++;
                }
            }

            auto infoIt = tileInfos.find(result.key);
            if (infoIt != tileInfos.end())
            {
                if (infoIt->second.loadedLODMask == 0) infoIt->second.state = TerrainTileStreamState::NotLoaded;
                else if (infoIt->second.currentLoadedLOD == infoIt->second.targetLOD) infoIt->second.state = TerrainTileStreamState::FullyLoaded;
                else if (infoIt->second.currentLoadedLOD == FALLBACK_LOD) infoIt->second.state = TerrainTileStreamState::FallbackOnly;
                else infoIt->second.state = TerrainTileStreamState::Streaming;
            }

            it = pendingLoads.erase(it);
        }

        // No load left that an edit could overtake: the stamps have nothing to guard.
        if (pendingLoads.empty())
            lastEditSequence.clear();
    }

    void TerrainStreamManager::submitAsyncLoad(const TerrainTileKey& key, size_t memEstimate)
    {
        if (!tileLoadContextProvider) return;

        // Phase 1 (main thread): gather file path + index entry — no I/O, just map lookups
        auto ctx = tileLoadContextProvider(key);
        if (!ctx.valid)
        {
            loadPutOff = loadPutOff || ctx.askAgain;
            return;
        }

        // The index entry below is a SNAPSHOT of absolute file offsets, read on a worker some
        // frames from now. terrainFileMutex() makes each read atomic against a rewrite, but it
        // cannot keep the snapshot current: a full save, a compaction or a material-path rewrite
        // landing in the gap relocates every record, and the worker would decode a different
        // tile's bytes at these offsets. Capture the epoch here and re-check it once the reads are
        // done — see terrain::terrainFileRelocationEpoch().
        const uint64_t submitEpoch = terrain::terrainFileRelocationEpoch();

        // Phase 2 (worker thread): perform actual file I/O
        auto future = std::async(std::launch::async, [ctx = std::move(ctx), submitEpoch]() -> TileLODLoadResult {
            TileLODLoadResult result;
            result.key = ctx.key;

            if (!ctx.hasMeshletCache || ctx.indexEntry.meshletDataOffset == 0)
                return result;

            if (terrain::TerrainSerializer::readTileLODData(ctx.filePath, ctx.indexEntry, result.lodData))
            {
                result.success = true;

                if (ctx.indexEntry.weightDataOffset != 0)
                    if (terrain::TerrainSerializer::readTileWeights(ctx.filePath, ctx.indexEntry, result.weightMap))
                        result.hasWeightMap = true;

                if (ctx.indexEntry.holeMaskDataOffset != 0)
                    if (terrain::TerrainSerializer::readTileHoleMask(ctx.filePath, ctx.indexEntry, result.holeMask))
                        result.hasHoleMask = true;
            }

            // Checked after the reads rather than before: every relocating commit bumps the epoch
            // under the exclusive lock and after its replacement, so a read that saw the new bytes
            // necessarily sees the new epoch too. Anything decoded from stale offsets is discarded
            // whole — a partially-correct tile is worse than a re-queued one.
            if (terrain::terrainFileRelocationEpoch() != submitEpoch)
            {
                TileLODLoadResult stale;
                stale.key = ctx.key;
                return stale;
            }

            return result;
        });

        pendingLoads.push_back({key, std::move(future), memEstimate, editSequence});
        pendingLoadKeys.insert(key);
        pendingMemoryReserved += memEstimate;
    }

    bool TerrainStreamManager::hasPendingLoad(const TerrainTileKey& key) const
    {
        return pendingLoadKeys.count(key) > 0;
    }

    void TerrainStreamManager::cancelPendingLoadsForTile(const TerrainTileKey& key)
    {
        // std::async futures block on destruction, so just let them complete naturally.
        // Mark for removal by erasing from the key set — pollCompletions will discard
        // the result when the tile is no longer in tileMap_.
        pendingLoadKeys.erase(key);
    }

}
