#include "TerrainService.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/TerrainSerializer.hpp"
#include "terrain/TerrainLayerSidecar.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "TerrainAssetMetadata.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include <asset/AssetRef.hpp>
#include "threading/JobSystem.hpp"
#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace services
{
    namespace
    {
        // VK-1653. Runs `fn` when the scope is left by any path, including an exception unwinding
        // through it. File-local like VFXSequenceRuntimeServiceImpl's: the codebase has no shared
        // scope guard.
        template <typename F>
        struct ScopeExit
        {
            F fn;
            explicit ScopeExit(F&& f) : fn(std::move(f)) {}
            ~ScopeExit() { fn(); }
            ScopeExit(const ScopeExit&) = delete;
            ScopeExit& operator=(const ScopeExit&) = delete;
        };

        // VK-1653. Lexical identity of a terrain path: normalised, forward slashes, and case-folded
        // on Windows, whose file systems are case-insensitive.
        std::string terrainPathKey(const std::string& path)
        {
            std::string key = std::filesystem::path(path).lexically_normal().generic_string();
            while (key.size() > 1 && key.back() == '/')
                key.pop_back();
#ifdef _WIN32
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
            return key;
        }

        // VK-1653. True when both paths name the same file. equivalent() is authoritative when both
        // exist -- it sees through case, separator style and links. When either does not exist it
        // reports an error, and the lexical key is all there is to compare.
        bool isSameTerrainFile(const std::string& a, const std::string& b)
        {
            if (a.empty() || b.empty())
                return false;

            std::error_code ec;
            const bool same = std::filesystem::equivalent(a, b, ec);
            if (!ec)
                return same;

            return terrainPathKey(a) == terrainPathKey(b);
        }

        bool owesMesh(const terrain::TerrainTile& tile)
        {
            return tile.isDirty && tile.dirtyLODMask != 0;
        }

        // An edit changed the tile before it had a mesh. The one in the file is out of date then.
        bool owesEditedMesh(const terrain::TerrainTile& tile, const terrain::TerrainFileCache& cache)
        {
            return owesMesh(tile) && cache.getDirtyCoords().contains(tile.coord);
        }

        void adoptWritten(terrain::TerrainFileCache& cache, const std::string& path,
                          const terrain::TerrainFileIndex& written)
        {
            if (written.entries.empty()) // a grid without tiles writes no file
                cache.refreshIndex(path);
            else
                cache.adoptIndex(path, written);
        }

        // Such a tile would be missing in the file after a full save, or empty.
        std::optional<terrain::TileCoord> findTileWithoutHeights(const terrain::TerrainGrid& grid,
                                                                 const terrain::TerrainFileCache& cache)
        {
            for (const terrain::TileCoord& coord : cache.getSavedCoords())
            {
                if (!grid.getTile(coord))
                    return coord;
            }
            for (const terrain::TerrainTile* tile : grid.getAllTiles())
            {
                if (!tile->hasHeightData())
                    return tile->coord;
            }
            return std::nullopt;
        }

        void reportUnreadableTile(const terrain::TileCoord& coord, const terrain::TerrainFileCache& cache)
        {
            vfLogError("TerrainService: Tile ({}, {}) cannot be read from {}. Nothing was saved, because the tile would be "
                       "lost. Save again, or remove the tile if its data is damaged.",
                       coord.x, coord.z, cache.getFilePath());
        }

        // The save writes the meshes as they are, and no tick rebuilds one while the save holds the lock.
        void rebuildOwedMeshes(terrain::TerrainGrid& grid)
        {
            // One pass rebuilds a few tiles, and a tile can owe its mesh again when a neighbour's heights change.
            for (auto passes = grid.getTileCount(); passes > 0; --passes)
            {
                if (std::ranges::none_of(grid.getAllTiles(), [](const auto* tile) { return tile && owesMesh(*tile); }))
                    return;
                grid.regenerateDirtyTiles(glm::vec3{0.0f});
            }
        }
    }

    bool TerrainService::prepareSave(uint64_t terrainEntityId)
    {
        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
            return false;

        auto& grid = *gridIt->second;
        auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt == fileCaches.end() || !cacheIt->second)
        {
            rebuildOwedMeshes(grid);
            return true;
        }

        if (!cacheIt->second->followFile() && findTileWithoutHeights(grid, *cacheIt->second))
        {
            const std::string& file = cacheIt->second->getFilePath();
            std::error_code ec;
            if (!std::filesystem::exists(file, ec) && !ec)
                vfLogError("TerrainService: {} is gone. It was renamed, moved or deleted while the terrain was open, and "
                           "the save needs its tiles that are not loaded. Nothing was saved. Put the file back under this "
                           "name and save again.", file);
            else
                vfLogError("TerrainService: {} cannot be read, and the save needs its tiles that are not loaded. "
                           "Nothing was saved. Another program may hold the file; save again.", file);
            return false;
        }

        auto& generator = grid.getGenerator();
        auto getTile = [&grid](const terrain::TileCoord& coord) -> const terrain::TerrainTile* {
            return grid.getTile(coord);
        };

        // Stream in all previously-saved tiles from file cache that aren't in the grid
        // so they are included in the save (streaming may have unloaded them).
        // Uses getSavedCoords() to skip entries with no file data (newly added, never saved).
        // This MUST run on the main thread to avoid racing with the render thread.
        auto availableCoords = cacheIt->second->getSavedCoords();
        TerrainPlantFiles& plants = plantFiles[terrainEntityId];
        for (const auto& coord : availableCoords)
        {
            if (!grid.getTile(coord) && grid.addTileFromFile(coord))
                plants.broughtInForSave(coord, *cacheIt->second);
        }

        for (auto* tile : grid.getAllTiles())
        {
            if (tile && !tile->hasHeightData())
                cacheIt->second->ensureHeightsLoaded(*tile);
            if (tile && !tile->hasAnyLODData() && !owesEditedMesh(*tile, *cacheIt->second))
                cacheIt->second->ensureLODsLoaded(*tile, generator, getTile);
        }

        if (const auto coord = findTileWithoutHeights(grid, *cacheIt->second))
        {
            reportUnreadableTile(*coord, *cacheIt->second);
            return false;
        }

        // VK-1647. Settle any outstanding recompose before the derived plane is written out. VFTR
        // carries DERIVED heights; the base blocks go to the sidecar. In the editor a stale plane
        // self-heals on the next load (a covered tile is re-marked stale when it streams in), but
        // GameExporter deliberately does not ship .vfterrainlayers — so a build exported while
        // tiles were still stale would carry ground the artist never authored, with nothing left
        // on disk to recompute it from.
        //
        // After the loop above, never before: addTileFromFile marks covered streamed-in tiles
        // stale, so draining first would leave exactly those tiles unsettled.
        grid.recomposeDirtyDerived(0);

        // Also the borders of the tiles that were loaded already: they got their neighbours back.
        rebuildOwedMeshes(grid);
        return true;
    }

    bool TerrainService::prepareSaveIncremental(uint64_t terrainEntityId)
    {
        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
            return false;

        auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt == fileCaches.end() || !cacheIt->second)
            return prepareSave(terrainEntityId);

        auto& grid = *gridIt->second;
        auto& cache = *cacheIt->second;

        // VK-1647. Settle outstanding recomposes FIRST, before anything below reads the dirty set.
        // A recompose calls fileCache->markDirty() on every tile it touches, so draining later
        // would either grow the set mid-iteration or leave those tiles out of this save entirely.
        // See prepareSave() for why a stale derived plane must never reach VFTR.
        grid.recomposeDirtyDerived(0);

        // Detect conditions that force a full save BEFORE the background thread starts,
        // because prepareSave() adds tiles to the grid (not thread-safe). Getting this wrong is
        // not merely a slow path: saveTerrainIncremental() falls back to saveTerrain() on the
        // background thread WITHOUT prepareSave(), and saveTerrain() writes only the tiles
        // currently resident in the grid — so with streaming on, every unloaded tile would be
        // silently dropped from the file.
        bool needsFullSave = cache.hasNewOrRemovedTiles();

        // VK-1647. Whatever the unbudgeted drain above could NOT settle forces a full save.
        //
        // The remainder is exactly "covered, stale, and not resident": the seed loop clears every
        // uncovered stale coord, and drops the flag for a covered tile it cannot compose. Unlike
        // prepareSave, this path deliberately never pages tiles in, so those coords would be
        // neither recomposed nor written — their on-disk bytes would stay the pre-operation
        // composite. Invisible in the editor, which recomposes them on the next load, but
        // GameExporter does not ship the sidecar, so an export would carry ground the artist never
        // authored. prepareSave streams the saved set back in, which is precisely the missing step.
        if (grid.getHeightLayers().staleCount() != 0)
            needsFullSave = true;

        // Nothing to write incrementally means saveTerrainIncremental() will full-save too.
        if (cache.getDirtyCount() == 0)
            needsFullSave = true;

        // Settle an interrupted earlier save here, on the main thread, rather than letting the
        // background job discover it: replaying a journal moves the on-disk header and index, so
        // the cache has to be refreshed afterwards, and refreshing is only safe out here.
        const std::string& cachedPath = cache.getFilePath();
        if (!cachedPath.empty())
        {
            const auto recovery = terrain::TerrainSerializer::recoverPending(cachedPath);
            if (recovery == terrain::TerrainRecoveryResult::Failed)
            {
                vfLogError("TerrainService: Could not recover an interrupted save for {}", cachedPath);
                return false;
            }
            if (recovery != terrain::TerrainRecoveryResult::NotNeeded)
                needsFullSave = true;

            // prepareSave() decides what a file that cannot be read means for the save.
            if (!cache.followFile() || cache.hasNewOrRemovedTiles())
                needsFullSave = true;
        }

        // Matches the serializer's guard: a dirty tile with no index slot cannot be written
        // incrementally, and prepareSave() below is what makes the full save that replaces it safe.
        if (!needsFullSave)
        {
            const auto& indexMap = cache.getIndexMap();
            for (const auto& coord : cache.getDirtyCoords())
            {
                if (indexMap.find(coord) == indexMap.end())
                {
                    needsFullSave = true;
                    break;
                }
            }
        }

        // Check whether the header would change size (material path length, or the optional
        // physics/streaming blocks toggling), which moves the index table.
        // NOTE: TerrainSerializer::saveIncremental() has a matching guard as a safety net, built
        // from the same terrain::serializedHeaderSize(). Both must agree — if updating one,
        // update the other. This one may be more eager, never less.
        if (!needsFullSave)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});

            bool hasPhysicsNow = false;
            if (registry.valid(ent) && registry.all_of<components::TerrainColliderComponent>(ent))
                hasPhysicsNow = registry.get<components::TerrainColliderComponent>(ent).hasCollider;

            const bool hasStreamingNow = persistedStreamingConfig(terrainEntityId).enabled;

            // Mirror what TerrainSerializer::computeFlags() would derive from the same configs.
            // Only these three flags affect header size, so the rest can stay as they were saved.
            terrain::TerrainFileHeader candidate = cache.getHeader();
            auto flagBits = static_cast<uint32_t>(candidate.flags);
            constexpr auto physicsBit = static_cast<uint32_t>(terrain::TerrainFormatFlags::HAS_PHYSICS_DATA);
            constexpr auto streamingBit = static_cast<uint32_t>(terrain::TerrainFormatFlags::HAS_STREAMING_CONFIG);
            flagBits = hasPhysicsNow ? (flagBits | physicsBit) : (flagBits & ~physicsBit);
            flagBits = hasStreamingNow ? (flagBits | streamingBit) : (flagBits & ~streamingBit);

            // VK-1646. HAS_EDIT_LAYER_SIDECAR gates an 8-byte header block, so the FIRST save after
            // a terrain gains its first layer — and the first after it loses its last — resizes the
            // header and can only be done by a full save.
            //
            // Predicting it here is not an optimisation. saveIncremental() answers that transition
            // with NeedsFullSave, and TerrainService::saveTerrainIncremental then calls saveTerrain()
            // on the BACKGROUND thread with no prepareSave() — which writes only the resident tiles
            // and, with streaming on, deletes every unloaded one. Missing this mirror is terrain loss.
            constexpr auto sidecarBit =
                static_cast<uint32_t>(terrain::TerrainFormatFlags::HAS_EDIT_LAYER_SIDECAR);
            const bool hasLayersNow = !grid.getHeightLayers().empty();
            flagBits = hasLayersNow ? (flagBits | sidecarBit) : (flagBits & ~sidecarBit);

            candidate.flags = static_cast<terrain::TerrainFormatFlags>(flagBits);

            // Resolving here also warms the AssetRef path cache on the main thread, so the
            // background save reads back the identical string.
            if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
                candidate.materialPath = registry.get<components::TerrainComponent>(ent).terrainMaterialRef.resolve();

            if (terrain::serializedHeaderSize(candidate) != cache.getIndexTableOffset())
                needsFullSave = true;
        }

        cache.setWholeSavePrepared(needsFullSave);
        if (needsFullSave)
        {
            vfLogInfo("TerrainService: Incremental save not possible, preparing full save");
            return prepareSave(terrainEntityId);
        }

        auto& generator = grid.getGenerator();
        auto getTile = [&grid](const terrain::TileCoord& coord) -> const terrain::TerrainTile* {
            return grid.getTile(coord);
        };

        // Only ensure dirty tiles have heights + LODs loaded
        for (const auto& coord : cache.getDirtyCoords())
        {
            auto* tile = grid.getTile(coord);
            if (!tile) continue;

            if (!tile->hasHeightData() && !cache.ensureHeightsLoaded(*tile))
            {
                reportUnreadableTile(coord, cache);
                return false;
            }
            if (!tile->hasAnyLODData() && !owesEditedMesh(*tile, cache))
                cache.ensureLODsLoaded(*tile, generator, getTile);
        }

        rebuildOwedMeshes(grid);
        return true;
    }

    terrain::TerrainStreamingConfig TerrainService::persistedStreamingConfig(uint64_t terrainEntityId) const
    {
        const auto streamerIt = worldStreamers.find(terrainEntityId);
        if (streamerIt != worldStreamers.end() && streamerIt->second)
        {
            const auto& live = streamerIt->second->getConfig();
            return {streamerIt->second->isEnabled(), live.loadRadius, live.unloadRadius, live.maxLoadsPerFrame,
                    live.maxUnloadsPerFrame};
        }

        // VK-1845: a terrain opened in World mode has no streamer, and a save wrote the defaults over its settings.
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt != fileCaches.end() && cacheIt->second)
            return cacheIt->second->getHeader().streamingConfig;
        return {};
    }

    // VK-1646. VFTR stores the DERIVED composite, which is correct -- it is the flattened artifact
    // geometry, physics, streaming and the shipped runtime all consume. The authoritative bases and
    // the layer stack go beside it in a `.vfterrainlayers` sidecar, written as part of the same
    // commit by TerrainSerializer::save().
    //
    // What is left here is the one case the serializer cannot answer for itself: a terrain that
    // still has authoring state but is being written by a path that does not carry it.
    void TerrainService::warnUnpersistedHeightLayers(const terrain::TerrainGrid& grid)
    {
        const terrain::TerrainHeightLayerStore& store = grid.getHeightLayers();
        if (!store.isEditingLocked())
            return;

        // Deliberately NOT gated on store.empty(). Locked-and-empty is the outcome of a sidecar
        // that failed to load at all, which is exactly the case where this save silently carries
        // no authoring state -- the one the artist most needs told about.
        if (store.empty())
        {
            vfLogWarning("TerrainService: layer editing is locked and no authoring state was "
                         "loaded, so this save carries none. The existing .vfterrainlayers sidecar "
                         "is left untouched on disk; repair or remove it and reopen the terrain to "
                         "recover the layer stack.");
            return;
        }

        vfLogWarning("TerrainService: {} reserved height layer(s) over {} authoritative base "
                     "block(s) are present but editing is locked; they will not be re-persisted "
                     "until the terrain's .vfterrainlayers sidecar is repaired or removed.",
                     store.layers().size(), store.baseCount());
    }

    const terrain::TerrainHeightLayerStore*
    TerrainService::persistableHeightLayers(const terrain::TerrainGrid& grid)
    {
        const terrain::TerrainHeightLayerStore& store = grid.getHeightLayers();
        return store.isEditingLocked() ? nullptr : &store;
    }

    void TerrainService::flushSaveResults()
    {
        std::vector<PendingSaveResult> drained;
        {
            std::lock_guard<std::mutex> lock(pendingSaveResultsMutex);
            if (pendingSaveResults.empty())
                return;
            drained.swap(pendingSaveResults);
        }

        // Drained before any of it is applied: publish() dispatches subscribers OUTSIDE the lock,
        // and a subscriber that triggers another save must not deadlock on a mutex we still hold.
        auto& registry = scene::EntityRegistry::getRegistry();

        for (const auto& parked : drained)
        {
            const entt::entity ent = internal::fromHandle(EntityHandle{parked.terrainEntityId});

            const auto gridIt = terrainGrids.find(parked.terrainEntityId);
            const auto known = fileCaches.find(parked.terrainEntityId);
            const bool isFirstSave = known == fileCaches.end() || !known->second;
            if (gridIt != terrainGrids.end() && isFirstSave && !parked.written.entries.empty())
            {
                const auto firstCache = std::make_shared<terrain::TerrainFileCache>(
                    parked.path, parked.written.header, parked.written.entries, parked.written.tableOffset);
                gridIt->second->setFileCache(firstCache);
                fileCaches[parked.terrainEntityId] = firstCache;
            }

            if (const auto cacheIt = fileCaches.find(parked.terrainEntityId);
                cacheIt != fileCaches.end() && cacheIt->second)
            {
                adoptWritten(*cacheIt->second, parked.path, parked.written);
                cacheIt->second->clearDirtyPlants();
                for (const auto* result : {&parked.vegetation, &parked.foliage})
                {
                    for (const terrain::TileCoord& coord : result->unwritten)
                        cacheIt->second->markPlantsDirty(coord);
                }
            }
            if (const auto plantsIt = plantFiles.find(parked.terrainEntityId); plantsIt != plantFiles.end())
            {
                plantsIt->second.applySave(PlantKind::Vegetation, parked.vegetation, parked.path);
                plantsIt->second.applySave(PlantKind::Foliage, parked.foliage, parked.path);
            }

            // The terrain can have been deleted while its save was in flight. The file on disk is
            // still correct and still worth announcing; only the component write is skipped.
            if (registry.valid(ent) && registry.all_of<components::TerrainComponent>(ent))
            {
                auto& comp = registry.get<components::TerrainComponent>(ent);
                comp.savePath = parked.path;
                comp.saveDirty = !parked.instancesSaved;

                if (parked.writesBounds)
                {
                    comp.gridMinX = parked.gridMinX;
                    comp.gridMinZ = parked.gridMinZ;
                    comp.gridMaxX = parked.gridMaxX;
                    comp.gridMaxZ = parked.gridMaxZ;
                    comp.activeTileCount = parked.activeTileCount;
                }

                if (parked.metaGuid.isValid())
                    comp.terrainRef = asset::AssetRef::fromGUIDAndPath(parked.metaGuid, parked.path);
            }

            events::terrain::TerrainSavedNotification savedNotification;
            savedNotification.terrainEntity = EntityHandle{parked.terrainEntityId};
            savedNotification.path = parked.path;
            events::EventDispatcher::instance().publish(savedNotification);
        }

        // The next tick looks at them again, and one that is still not in a file waits for the next save.
        std::ranges::move(unloadsAfterSave, std::back_inserter(pendingSectorTileActions));
        unloadsAfterSave.clear();
    }

    // VK-1653. The editor's lock -> prepare -> save -> flush -> unlock sequence (TerrainSaveJob), run synchronously on
    // the main thread so MCP scene_save can persist terrain and then serialize the scene in one call.
    std::vector<TerrainSaveOutcome> TerrainService::saveTerrains(const std::vector<TerrainSaveRequest>& requests)
    {
        std::vector<TerrainSaveOutcome> outcomes(requests.size());
        for (size_t i = 0; i < requests.size(); ++i)
        {
            outcomes[i].terrainEntity = requests[i].terrainEntity;
            outcomes[i].path = requests[i].path;
        }

        // exchange, not load-then-store. The TerrainSaveJob of an editor window holds this flag from
        // its prepare until its poll, with the write running on a worker in between, and the
        // async load holds it too: taking it atomically turns "another save is mid-flight" into a
        // refusal instead of a second writer on the same grid. A refused call never touches the
        // flag, so it cannot release a lock it does not own.
        if (saveInProgress.exchange(true, std::memory_order_acq_rel))
        {
            for (auto& outcome : outcomes)
                outcome.error = "a terrain save or load is already in progress";
            return outcomes;
        }

        // Flush THEN unlock, on every path including an exception -- the order
        // TerrainSaveJob::finish uses. Every save below parks its TerrainComponent update
        // (savePath, saveDirty, terrainRef, bounds) rather than applying it, and the caller reads
        // those right after this returns: a scene serialized next resolves terrainRef/savePath to
        // know what to reload. Flushing under the lock keeps the save and the bookkeeping that marks
        // the terrain clean one indivisible step.
        ScopeExit unlockAfterFlush([this]()
        {
            try
            {
                flushSaveResults();
            }
            catch (...)
            {
                vfLogError("TerrainService: applying terrain save results failed; releasing the save lock anyway");
            }
            saveInProgress.store(false, std::memory_order_release);
        });

        auto& registry = scene::EntityRegistry::getRegistry();

        // Claimed by requests that passed validation, so a duplicate is refused rather than written
        // twice. First claim wins; a later request reports the conflict.
        std::vector<uint64_t> claimedTerrains;
        std::vector<std::string> claimedPaths;

        for (size_t i = 0; i < requests.size(); ++i)
        {
            const TerrainSaveRequest& request = requests[i];
            TerrainSaveOutcome& outcome = outcomes[i];

            try
            {
                // Unlike the authoring commands, an invalid id does not mean "the only terrain": a
                // save request that names nothing is a caller bug, not a shorthand.
                if (!request.terrainEntity.isValid())
                {
                    outcome.error = "the save request names no terrain";
                    continue;
                }

                // Same resolution as the authoring commands: a tile id saves its terrain, and an
                // empty shell or a non-terrain is refused with the reason.
                EntityHandle terrainHandle;
                std::string resolveError;
                if (!resolveAuthoringGrid(request.terrainEntity, terrainHandle, resolveError))
                {
                    outcome.error = resolveError;
                    continue;
                }
                outcome.terrainEntity = terrainHandle;
                const uint64_t terrainId = terrainHandle.id;

                const std::string& path = request.path;
                if (path.empty())
                {
                    outcome.error = std::format("no path given for terrain {}", terrainId);
                    continue;
                }

                const std::filesystem::path target(path);
                if (!target.is_absolute())
                {
                    outcome.error = std::format("{} is not an absolute path", path);
                    continue;
                }

                std::string extension = target.extension().string();
                std::transform(extension.begin(), extension.end(), extension.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (extension != ".vfterrain")
                {
                    outcome.error = std::format("{} is not a .vfTerrain path", path);
                    continue;
                }

                if (std::find(claimedTerrains.begin(), claimedTerrains.end(), terrainId) != claimedTerrains.end())
                {
                    outcome.error = std::format("terrain {} appears more than once in this save", terrainId);
                    continue;
                }

                if (std::any_of(claimedPaths.begin(), claimedPaths.end(),
                                [&path](const std::string& claimed) { return isSameTerrainFile(claimed, path); }))
                {
                    outcome.error = std::format("{} is the target of another terrain in this save", path);
                    continue;
                }

                // Another live terrain's file: its savePath (what a scene reload reads) or the file
                // its tile cache streams from. Writing over either loses that terrain.
                std::optional<uint64_t> owner;
                for (const auto& [otherId, otherGrid] : terrainGrids)
                {
                    if (otherId == terrainId || !otherGrid)
                        continue;

                    std::string otherSavePath;
                    const entt::entity otherEnt = internal::fromHandle(EntityHandle{otherId});
                    if (registry.valid(otherEnt) && registry.all_of<components::TerrainComponent>(otherEnt))
                        otherSavePath = registry.get<components::TerrainComponent>(otherEnt).savePath;

                    const auto otherCacheIt = fileCaches.find(otherId);
                    const std::string otherCachePath = (otherCacheIt != fileCaches.end() && otherCacheIt->second)
                        ? otherCacheIt->second->getFilePath()
                        : std::string{};

                    if (isSameTerrainFile(otherSavePath, path) || isSameTerrainFile(otherCachePath, path))
                    {
                        owner = otherId;
                        break;
                    }
                }
                if (owner)
                {
                    outcome.error = std::format("{} belongs to terrain {}", path, *owner);
                    continue;
                }

                claimedTerrains.push_back(terrainId);
                claimedPaths.push_back(path);

                std::error_code directoryError;
                std::filesystem::create_directories(target.parent_path(), directoryError);
                if (directoryError)
                {
                    outcome.error = std::format("could not create the folder for {}: {}", path,
                                                directoryError.message());
                    continue;
                }

                // Incremental ONLY into the terrain's own file. An incremental save patches tile
                // records in place at offsets taken from THIS terrain's cached index, so aimed at any
                // other existing file it would splice this terrain's tiles into that file's layout.
                // TerrainSaveJob::start follows the same rule.
                const auto cacheIt = fileCaches.find(terrainId);
                const std::string ownFile = (cacheIt != fileCaches.end() && cacheIt->second)
                    ? cacheIt->second->getFilePath()
                    : std::string{};
                std::error_code existsError;
                const bool incremental = std::filesystem::exists(target, existsError) &&
                                         isSameTerrainFile(ownFile, path);

                // prepareSaveIncremental falls back to prepareSave by itself whenever the file layout
                // forces a full rewrite, and saveTerrainIncremental then takes the matching full path,
                // so `incremental` records the path chosen here rather than the bytes that moved.
                const bool prepared = incremental ? prepareSaveIncremental(terrainId) : prepareSave(terrainId);
                if (!prepared)
                {
                    outcome.error = std::format("could not prepare terrain {} for saving (see the log)", terrainId);
                    continue;
                }

                const bool saved = incremental ? saveTerrainIncremental(terrainId, path)
                                               : saveTerrain(terrainId, path);
                if (!saved)
                {
                    outcome.error = std::format("writing {} or its vegetation and foliage failed (see the log)", path);
                    continue;
                }

                outcome.success = true;
                outcome.incremental = incremental;
            }
            catch (const std::exception& e)
            {
                outcome.error = std::format("saving {} failed: {}", request.path, e.what());
            }
            catch (...)
            {
                outcome.error = std::format("saving {} failed", request.path);
            }
        }

        return outcomes;
    }

    // VK-1646. Every outcome below keeps the terrain itself loadable — the flattened VFTR is
    // complete on its own, and nothing here can prevent it opening. What varies is only whether
    // layer AUTHORING is available, because that depends on the authoritative bases that live in
    // the sidecar. Failing loudly and degrading is the whole point: the alternative is composing
    // an artist's road over ground it was never authored against.
    void TerrainService::loadHeightLayerSidecar(const std::string& path,
                                                const terrain::TerrainFileHeader& header,
                                                terrain::TerrainGrid& grid)
    {
        // Authoring-only data, deliberately excluded from game exports. In a shipped build the
        // marker is set and the sidecar is legitimately absent, so every branch below would be
        // noise in a player's log.
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            return;

        const bool marked = terrain::hasFlag(header.flags,
                                             terrain::TerrainFormatFlags::HAS_EDIT_LAYER_SIDECAR);
        const auto sidecarPath = terrain::terrainLayerSidecarPath(path);

        if (!marked)
        {
            // An unmarked sidecar is an orphan: a terrain saved by a build that did not carry the
            // store, or a leftover beside a file that has since been replaced. It is never applied
            // — and never deleted either. Removing a file on a load path is the one irreversible
            // thing this code could do, and we cannot tell garbage from the survivor of a crash the
            // user still wants back.
            terrain::TerrainLayerSidecarMeta orphanMeta;
            if (terrain::peekTerrainLayerSidecar(sidecarPath, orphanMeta) !=
                terrain::TerrainLayerSidecarStatus::Absent)
            {
                vfLogWarning("TerrainService: {} exists but {} does not claim an edit-layer "
                             "sidecar, so it is being ignored. Delete it if it is stale.",
                             sidecarPath.string(), path);
            }
            return;
        }

        terrain::TerrainHeightLayerStore& store = grid.getHeightLayers();

        // Straight out of the header the caller already parsed. No second read of the terrain, and
        // nothing derived from its bytes — see TerrainFileHeader::editLayerGenerationId for why
        // that matters.
        const uint64_t generationId = header.editLayerGenerationId;

        terrain::TerrainLayerSidecarMeta meta;
        const auto status =
            terrain::readTerrainLayerSidecar(sidecarPath, generationId, meta, store);

        switch (status)
        {
        case terrain::TerrainLayerSidecarStatus::Ok:
            vfLogInfo("TerrainService: Loaded {} height layer(s) over {} authoritative base "
                      "block(s) from {}",
                      store.layers().size(), store.baseCount(), sidecarPath.string());
            return;

        case terrain::TerrainLayerSidecarStatus::Absent:
            vfLogWarning("TerrainService: {} claims an edit-layer sidecar but {} is missing. The "
                         "terrain loads flattened and layer editing is disabled; restore the file "
                         "to recover the layer stack.", path, sidecarPath.string());
            break;

        case terrain::TerrainLayerSidecarStatus::Stale:
            vfLogWarning("TerrainService: {} was written for a different generation of {} "
                         "(sidecar {:#x}, terrain {:#x}) — most likely a save interrupted between "
                         "the two files, or one of them restored on its own. Loading flattened "
                         "with layer editing disabled.",
                         sidecarPath.string(), path, meta.generationId, generationId);
            break;

        case terrain::TerrainLayerSidecarStatus::Degraded:
            vfLogError("TerrainService: {} contains a layer type this build cannot evaluate. "
                       "Applying part of a stack would compose ground the artist never authored, "
                       "so none of it is applied and layer editing is disabled.",
                       sidecarPath.string());
            break;

        case terrain::TerrainLayerSidecarStatus::VersionMismatch:
            // VK-1648. Deliberately not phrased as damage. VFTL has no backward compatibility by
            // design, so every format bump makes every sidecar on disk land here at once — and
            // "corrupt or truncated" would send the artist hunting a disk fault that is not there.
            //
            // It does NOT promise migration either: nothing was read, so a re-save has no stack to
            // write back. The sidecar is left on disk untouched (persistableHeightLayers withholds
            // the empty store from the serializer) and the layers have to be re-authored.
            vfLogWarning("TerrainService: {} was written by a different build of the editor "
                         "(VFTL format {}.{}.{} expected) and cannot be read. The terrain loads "
                         "flattened with layer editing disabled; the sidecar is left in place but "
                         "its layers must be re-authored.",
                         sidecarPath.string(), terrain::TERRAIN_LAYER_VERSION_MAJOR,
                         terrain::TERRAIN_LAYER_VERSION_MINOR, terrain::TERRAIN_LAYER_VERSION_PATCH);
            break;

        case terrain::TerrainLayerSidecarStatus::Invalid:
            vfLogError("TerrainService: {} is corrupt or truncated. The terrain loads flattened "
                       "and layer editing is disabled.", sidecarPath.string());
            break;
        }

        store.setEditingLocked(true);
    }

    bool TerrainService::saveTerrainIncremental(uint64_t terrainEntityId, const std::string& path)
    {
        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
        {
            vfLogError("TerrainService: No terrain grid for entity {}", terrainEntityId);
            return false;
        }

        auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt == fileCaches.end() || !cacheIt->second)
        {
            vfLogInfo("TerrainService: No file cache, falling back to full save");
            return saveTerrain(terrainEntityId, path); // warns about layers on its own path
        }

        warnUnpersistedHeightLayers(*gridIt->second);

        auto& cache = *cacheIt->second;

        // If tiles were added/removed, tile count changed → fall back to full save
        // Note: prepareSaveIncremental() on the main thread should have already detected this
        // and called prepareSave(). We only call saveTerrain() here (no prepareSave — unsafe on bg thread).
        if (cache.hasNewOrRemovedTiles() || cache.isWholeSavePrepared())
        {
            vfLogInfo("TerrainService: The whole terrain was prepared, so all of it is saved");
            return saveTerrain(terrainEntityId, path);
        }

        if (cache.getDirtyCount() == 0)
        {
            // No dirty tiles, but config changes (material path, streaming/physics) still need
            // persisting. prepareSaveIncremental() forces prepareSave() for this case, so the
            // grid is fully resident and saveTerrain() cannot drop streamed-out tiles here.
            vfLogInfo("TerrainService: No dirty tiles, falling back to full save for config changes");
            return saveTerrain(terrainEntityId, path);
        }

        // Gather physics and streaming config from components
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});

        if (!registry.valid(ent) || !registry.all_of<components::TerrainComponent>(ent))
        {
            vfLogError("TerrainService: Entity {} has no TerrainComponent", terrainEntityId);
            return false;
        }

        terrain::TerrainPhysicsConfig physicsConfig;
        if (registry.all_of<components::TerrainColliderComponent>(ent))
        {
            const auto& cc = registry.get<components::TerrainColliderComponent>(ent);
            physicsConfig.hasCollider = cc.hasCollider;
            physicsConfig.collisionLayer = cc.collisionLayer;
            physicsConfig.friction = cc.friction;
            physicsConfig.restitution = cc.restitution;
        }

        const terrain::TerrainStreamingConfig streamingConfig = persistedStreamingConfig(terrainEntityId);

        auto& comp = registry.get<components::TerrainComponent>(ent);

        terrain::TerrainIncrementalSaveParams incParams;
        incParams.path = path;
        incParams.grid = gridIt->second.get();
        incParams.dirtyCoords = &cache.getDirtyCoords();
        incParams.currentHeader = cache.getHeader();
        incParams.indexTableOffset = cache.getIndexTableOffset();
        incParams.currentIndexMap = &cache.getIndexMap();
        // Same source as the full save — the live component, not the stale on-disk header.
        incParams.materialPath = comp.terrainMaterialRef.resolve();
        incParams.physicsConfig = physicsConfig;
        incParams.streamingConfig = streamingConfig;

        // VK-1646. Same opt-in as the full save: the sidecar is rewritten whole on every commit
        // that carries authoring state, and the generation id in the header is re-stamped with it.
        const auto incrementalGuid = peekOrMintTerrainGuid(path);
        // Withheld when editing is locked -- see persistableHeightLayers(). Passing an empty
        // store here would clear bit 6 AND delete the sidecar the failed load could not read.
        incParams.heightLayers = persistableHeightLayers(*gridIt->second);
        incParams.terrainGuid = incrementalGuid.getValue();

        terrain::TerrainFileIndex written;
        const auto result = terrain::TerrainSerializer::saveIncremental(incParams, &written);

        if (result == terrain::TerrainIncrementalSaveResult::NeedsFullSave)
        {
            // Only this outcome is safe to answer with a full save. prepareSaveIncremental() checks
            // the same conditions on the main thread and calls prepareSave() for them, so the grid
            // is resident and saveTerrain() cannot drop a streamed-out tile.
            vfLogWarning("TerrainService: Incremental save not applicable, falling back to full save");
            return saveTerrain(terrainEntityId, path);
        }

        if (result == terrain::TerrainIncrementalSaveResult::Failed)
        {
            // A real IO failure. Falling back here would run saveTerrain() without prepareSave(),
            // which writes only the resident tiles — with streaming on that deletes every unloaded
            // tile from the file. Report the failure and leave the file as it is instead.
            vfLogError("TerrainService: Incremental save failed for {}; the file is unchanged", path);
            return false;
        }

        // Post-save bookkeeping
        size_t savedCount = cache.getDirtyCount();

        PendingSaveResult parked;
        const bool plantsSaved = savePlants(terrainEntityId, path, parked);

        // Reclaim the records superseded by this and earlier incremental saves, once enough of them
        // have piled up. Deliberately after the commit succeeded and deliberately unable to fail
        // the save: compaction is atomic, so a failure leaves a valid — merely fat — file, and
        // routing that into the full-save fallback would turn a space optimisation into data loss.
        // It moves the tiles once more, and hands out the index of that.
        bool compacted = false;
        if (!terrain::TerrainSerializer::compactIfNeeded(path, &compacted, &written))
            vfLogWarning("TerrainService: Compaction of {} did not run; the file remains valid", path);
        else if (compacted)
            vfLogInfo("TerrainService: Compacted {}", path);

        // Same metadata contract as the full save — see refreshTerrainSidecar().
        const auto metaGuid = refreshTerrainSidecar(path, incrementalGuid);

        // VK-1648. Parked, not applied: this runs on a JobSystem worker. See PendingSaveResult.
        // The incremental path leaves the bounds and tile count alone, so writesBounds stays false.
        {
            parked.terrainEntityId = terrainEntityId;
            parked.path = path;
            parked.metaGuid = metaGuid;
            parked.instancesSaved = plantsSaved;
            parked.written = std::move(written);

            std::lock_guard<std::mutex> lock(pendingSaveResultsMutex);
            pendingSaveResults.push_back(std::move(parked));
        }

        vfLogInfo("TerrainService: Incremental save completed ({} tiles updated)", savedCount);
        return plantsSaved;
    }

    bool TerrainService::savePlants(uint64_t terrainEntityId, const std::string& path, PendingSaveResult& parked) const
    {
        try
        {
            const bool vegetationSaved = saveVegetation(terrainEntityId, path, parked.vegetation);
            const bool foliageSaved = saveFoliage(terrainEntityId, path, parked.foliage);
            return vegetationSaved && foliageSaved;
        }
        catch (const std::exception& e)
        {
            vfLogError("TerrainService: Failed to save the vegetation and foliage of {}: {}", path, e.what());
        }

        // Nobody knows what was written, so every tile stays loaded until a save writes its plants.
        for (const terrain::TerrainTile* tile : terrainGrids.at(terrainEntityId)->getAllTiles())
            parked.vegetation.unwritten.push_back(tile->coord);
        return false;
    }

    bool TerrainService::saveTerrain(uint64_t terrainEntityId, const std::string& path)
    {
        auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
        {
            vfLogError("TerrainService: No terrain grid for entity {}", terrainEntityId);
            return false;
        }

        warnUnpersistedHeightLayers(*gridIt->second);

        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity ent = internal::fromHandle(EntityHandle{terrainEntityId});

        if (!registry.valid(ent) || !registry.all_of<components::TerrainComponent>(ent))
        {
            vfLogError("TerrainService: Entity {} has no TerrainComponent", terrainEntityId);
            return false;
        }

        const auto& comp = registry.get<components::TerrainComponent>(ent);

        terrain::TerrainTileConfig tileConfig;
        switch (comp.resolution)
        {
        case 0: tileConfig.resolution = terrain::TileResolution::Low; break;
        case 1: tileConfig.resolution = terrain::TileResolution::Medium; break;
        case 2: tileConfig.resolution = terrain::TileResolution::High; break;
        default: tileConfig.resolution = terrain::TileResolution::Low; break;
        }
        tileConfig.worldTileSize = comp.worldTileSize;
        tileConfig.maxHeight = comp.maxHeight;
        tileConfig.minHeight = comp.minHeight;

        terrain::TerrainPhysicsConfig physicsConfig;
        if (registry.all_of<components::TerrainColliderComponent>(ent))
        {
            const auto& cc = registry.get<components::TerrainColliderComponent>(ent);
            physicsConfig.hasCollider = cc.hasCollider;
            physicsConfig.collisionLayer = cc.collisionLayer;
            physicsConfig.friction = cc.friction;
            physicsConfig.restitution = cc.restitution;
        }

        const terrain::TerrainStreamingConfig streamingConfig = persistedStreamingConfig(terrainEntityId);

        // Compute actual bounds from grid tiles (supports sparse/dynamic grids)
        int32_t boundsMinX, boundsMinZ, boundsMaxX, boundsMaxZ;
        gridIt->second->computeBounds(boundsMinX, boundsMinZ, boundsMaxX, boundsMaxZ);

        terrain::TerrainSaveParams saveParams;
        saveParams.path = path;
        saveParams.grid = gridIt->second.get();
        saveParams.config = tileConfig;
        saveParams.gridMinX = boundsMinX;
        saveParams.gridMinZ = boundsMinZ;
        saveParams.gridMaxX = boundsMaxX;
        saveParams.gridMaxZ = boundsMaxZ;
        saveParams.materialPath = comp.terrainMaterialRef.resolve();
        saveParams.physicsConfig = physicsConfig;
        saveParams.streamingConfig = streamingConfig;

        // VK-1646. The authoritative bases and the layer stack go out as a `.vfterrainlayers`
        // sidecar in the same commit as the terrain, marked by VFTR flag bit 6.
        //
        // The GUID has to be resolved BEFORE the save, because the sidecar stamps it — and
        // refreshTerrainSidecar() below cannot supply it on a first save, where no .vfmeta exists
        // yet. Both calls agree on one value by passing it through.
        const auto terrainGuid = peekOrMintTerrainGuid(path);
        // Withheld when editing is locked -- see persistableHeightLayers().
        saveParams.heightLayers = persistableHeightLayers(*gridIt->second);
        saveParams.terrainGuid = terrainGuid.getValue();

        terrain::TerrainFileIndex written;
        bool result = terrain::TerrainSerializer::save(saveParams, &written);

        if (result)
        {
            PendingSaveResult parked;
            const bool plantsSaved = savePlants(terrainEntityId, path, parked);

            // Create or update .vfmeta sidecar, persisting the GUID the layer sidecar was stamped
            // with so the two never disagree about which asset this is.
            const auto metaGuid = refreshTerrainSidecar(path, terrainGuid);

            // VK-1648. Parked, not applied: this runs on a JobSystem worker. See PendingSaveResult.
            {
                parked.terrainEntityId = terrainEntityId;
                parked.path = path;
                parked.metaGuid = metaGuid;
                parked.instancesSaved = plantsSaved;
                parked.written = std::move(written);
                parked.writesBounds = true;
                parked.gridMinX = boundsMinX;
                parked.gridMinZ = boundsMinZ;
                parked.gridMaxX = boundsMaxX;
                parked.gridMaxZ = boundsMaxZ;
                parked.activeTileCount = static_cast<uint32_t>(gridIt->second->getTileCount());

                std::lock_guard<std::mutex> lock(pendingSaveResultsMutex);
                pendingSaveResults.push_back(std::move(parked));
            }

            vfLogInfo("TerrainService: Saved terrain to {}", path);
            return plantsSaved;
        }

        return false;
    }

    EntityHandle TerrainService::loadTerrain(const std::string& path, const asset::AssetRef& terrainRef)
    {
        terrain::TerrainFileHeader header;
        std::vector<terrain::TileIndexEntry> index;
        uint64_t indexTableOffset = 0;

        // A save interrupted by a crash leaves its commit in a journal beside the file. Settle it
        // before anything reads the header, or the header and index may still be the spliced
        // halves the crash left behind.
        if (terrain::TerrainSerializer::recoverPending(path) == terrain::TerrainRecoveryResult::Failed)
        {
            vfLogError("TerrainService: Could not recover an interrupted save for {}", path);
            return {};
        }

        if (!terrain::TerrainSerializer::readHeader(path, header, index, &indexTableOffset))
        {
            vfLogError("TerrainService: Failed to read terrain header from {}", path);
            return {};
        }

        return finishLoadTerrain(header, index, path, indexTableOffset, terrainRef);
    }

    void TerrainService::loadInitialTiles(
        terrain::TerrainGrid& grid,
        const terrain::TerrainFileHeader& header,
        const std::vector<terrain::TileIndexEntry>& index)
    {
        if (header.streamingConfig.enabled)
        {
            // Distance measured from world origin (0,0). The streamer corrects
            // to actual camera position on the first frame after load.
            float loadRadiusSq = header.streamingConfig.loadRadius * header.streamingConfig.loadRadius;
            float tileSize = header.worldTileSize;

            for (const auto& entry : index)
            {
                float cx = (static_cast<float>(entry.coordX) + 0.5f) * tileSize;
                float cz = (static_cast<float>(entry.coordZ) + 0.5f) * tileSize;
                if (cx * cx + cz * cz <= loadRadiusSq)
                    grid.addTileFromFile(terrain::TileCoord{entry.coordX, entry.coordZ});
            }
        }
        else
        {
            grid.loadMetadataOnly(header, index);
        }
    }

    void TerrainService::initTerrainComponent(
        components::TerrainComponent& comp,
        const terrain::TerrainFileHeader& header,
        const std::string& path,
        uint32_t activeTileCount,
        const asset::AssetRef& terrainRef)
    {
        comp.resolution = header.resolution;
        comp.worldTileSize = header.worldTileSize;
        comp.maxHeight = header.maxHeight;
        comp.minHeight = header.minHeight;
        comp.gridMinX = header.gridMinX;
        comp.gridMinZ = header.gridMinZ;
        comp.gridMaxX = header.gridMaxX;
        comp.gridMaxZ = header.gridMaxZ;
        comp.terrainMaterialRef = asset::AssetRef::fromPath(header.materialPath);
        comp.isActive = true;
        comp.isDirty = false;
        comp.activeTileCount = activeTileCount;
        comp.visibleTileCount = 0;
        comp.terrainRef = terrainRef.isValid() ? terrainRef : asset::AssetRef::fromPath(path);
        comp.savePath = path;
        comp.saveDirty = false;
    }

    void TerrainService::publishTerrainCreated(EntityHandle handle, const terrain::TerrainFileHeader& header)
    {
        events::terrain::TerrainCreatedNotification notification;
        notification.terrainEntity = handle;
        notification.config.resolution = header.resolution;
        notification.config.worldTileSize = header.worldTileSize;
        notification.config.maxHeight = header.maxHeight;
        notification.config.minHeight = header.minHeight;
        notification.config.terrainMaterialPath = header.materialPath;
        notification.config.tilesX = header.gridMaxX - header.gridMinX + 1;
        notification.config.tilesZ = header.gridMaxZ - header.gridMinZ + 1;
        events::EventDispatcher::instance().publish(notification);
    }

    EntityHandle TerrainService::finishLoadTerrain(
        terrain::TerrainFileHeader& header,
        std::vector<terrain::TileIndexEntry>& index,
        const std::string& path,
        uint64_t indexTableOffset,
        const asset::AssetRef& terrainRef)
    {
        terrain::TerrainTileConfig tileConfig;
        tileConfig.resolution = static_cast<terrain::TileResolution>(header.resolution);
        tileConfig.worldTileSize = header.worldTileSize;
        tileConfig.maxHeight = header.maxHeight;
        tileConfig.minHeight = header.minHeight;
        tileConfig.skirtDepth = header.skirtDepth;

        auto grid = std::make_unique<terrain::TerrainGrid>(tileConfig);
        auto cache = std::make_shared<terrain::TerrainFileCache>(path, header, index, indexTableOffset);
        grid->setFileCache(cache);

        // Before any tile is materialised: coverage decides where a sculpt writes, so it has to be
        // settled while nothing can be sculpting.
        loadHeightLayerSidecar(path, header, *grid);

        loadInitialTiles(*grid, header, index);

        scene::Entity parentEntity("Terrain");
        sceneGraph->addChild(sceneGraph->GetRoot(), parentEntity);

        auto& terrainComp = parentEntity.addComponent<components::TerrainComponent>();
        initTerrainComponent(terrainComp, header, path, static_cast<uint32_t>(grid->getTileCount()),
                             terrainRef);

        EntityHandle parentHandle = internal::toHandle(parentEntity.getHandle());
        createTileEntities(parentHandle, *grid);

        terrainGrids[parentHandle.id] = std::move(grid);
        fileCaches[parentHandle.id] = cache;

        if (!worldModeActive)
        {
            terrain::StreamingConfig stCfg{
                header.streamingConfig.loadRadius, header.streamingConfig.unloadRadius,
                header.streamingConfig.maxLoadsPerFrame, header.streamingConfig.maxUnloadsPerFrame};
            auto streamer = std::make_unique<terrain::TerrainWorldStreamer>(stCfg);
            streamer->setEnabled(header.streamingConfig.enabled);
            worldStreamers[parentHandle.id] = std::move(streamer);
        }

        if (!header.materialPath.empty())
            syncWeightMapLayerCount(parentHandle.id, header.materialPath);

        publishTerrainCreated(parentHandle, header);

        if (header.physicsConfig.hasCollider && physicsProvider)
        {
            auto& cc = parentEntity.addComponent<components::TerrainColliderComponent>();
            cc.collisionLayer = header.physicsConfig.collisionLayer;
            cc.friction = header.physicsConfig.friction;
            cc.restitution = header.physicsConfig.restitution;
            addTerrainCollider(parentHandle);
        }

        if (header.streamingConfig.enabled)
            vfLogInfo("TerrainService: Loaded terrain with {}/{} initial tiles (streaming) from {}",
                      terrainComp.activeTileCount, header.tileCount, path);
        else
            vfLogInfo("TerrainService: Loaded terrain with {} tiles from {}", header.tileCount, path);

        loadVegetation(parentHandle.id, path);
        loadFoliage(parentHandle.id, path);

        // If world mode is already active with loaded sectors, activate their terrain tiles
        activateTilesForLoadedSectors();

        return parentHandle;
    }

}
