#include "NavmeshTileManager.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/terrain/BrushEvents.hpp"
#include "../../events/terrain/HoleBrushEvents.hpp"
#include "../../events/navmesh/NavmeshEvents.hpp"
#include "threading/JobSystem.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <iterator>
#include <utility>

namespace services
{
    namespace
    {
        ::events::navmesh::NavmeshStreamingConfig toStreamingConfig(const navigation::NavmeshIndexStreamingSettings& s)
        {
            ::events::navmesh::NavmeshStreamingConfig cfg;
            cfg.loadRadius = s.loadRadius;
            cfg.unloadRadius = s.unloadRadius;
            cfg.maxLoadsPerFrame = s.maxLoadsPerFrame;
            cfg.maxUnloadsPerFrame = s.maxUnloadsPerFrame;
            for (int i = 0; i < 3; ++i)
                cfg.lodDistances[i] = s.lodDistances[i];
            return cfg;
        }

        navigation::NavmeshIndexStreamingSettings toIndexStreamingSettings(
            const ::events::navmesh::NavmeshStreamingConfig& cfg, bool enabled)
        {
            navigation::NavmeshIndexStreamingSettings s;
            s.enabled = enabled ? 1 : 0;
            s.loadRadius = cfg.loadRadius;
            s.unloadRadius = cfg.unloadRadius;
            s.maxLoadsPerFrame = cfg.maxLoadsPerFrame;
            s.maxUnloadsPerFrame = cfg.maxUnloadsPerFrame;
            for (int i = 0; i < 3; ++i)
                s.lodDistances[i] = cfg.lodDistances[i];
            return s;
        }

        std::vector<navigation::NavmeshTileCoord> tilesTouching(const glm::vec3& boundsMin, const glm::vec3& boundsMax,
                                                                const types::NavmeshBakeSettings& settings)
        {
            float tileWorldSize = settings.tileSize * settings.cellSize;
            int minTileX = static_cast<int>(std::floor(boundsMin.x / tileWorldSize));
            int maxTileX = static_cast<int>(std::floor((boundsMax.x - 0.001f) / tileWorldSize));
            int minTileZ = static_cast<int>(std::floor(boundsMin.z / tileWorldSize));
            int maxTileZ = static_cast<int>(std::floor((boundsMax.z - 0.001f) / tileWorldSize));

            std::vector<navigation::NavmeshTileCoord> result;
            for (int x = minTileX; x <= maxTileX; ++x)
                for (int z = minTileZ; z <= maxTileZ; ++z)
                    result.push_back({x, z});
            return result;
        }

        bool isSameFolder(const std::string& a, const std::string& b)
        {
            std::error_code ec;
            return a == b || std::filesystem::equivalent(a, b, ec);
        }

        // After LOD 0, whose write deletes the coarse files of the tile.
        bool saveCoarseVersions(navigation::NavmeshTileCache& cache, const navigation::NavmeshTileCoord& coord,
                                const std::vector<navigation::NavmeshTileData>& tiles)
        {
            return std::ranges::all_of(tiles, [&](const auto& tile)
            {
                return cache.saveTile(navigation::NavmeshTileLodKey{coord.x, coord.z, tile.lod}, tile);
            });
        }
    }

    NavmeshTileManager::NavmeshTileManager(INavmeshProvider* provider,
                                           const types::NavmeshBakeSettings& settings,
                                           CollectGeometryFunc collectTileGeometryFunc)
        : navmeshProvider(provider), bakeSettings(settings),
          collectTileGeometry(std::move(collectTileGeometryFunc))
    {
    }

    NavmeshTileManager::~NavmeshTileManager()
    {
        // They still write their results here.
        for (auto& pending : pendingTileBakes)
            pending.handle.wait();
    }

    void NavmeshTileManager::registerEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        brushAppliedToken = dispatcher.subscribe<events::brush::BrushAppliedNotification>(
            [this](const events::brush::BrushAppliedNotification& notif)
            {
                if (!navmeshProvider->hasNavmesh() && !worldBake)
                    return;
                auto coord = worldToTileCoord(notif.position);
                markTileDirty(coord.x, coord.z);
                markTileDirty(coord.x - 1, coord.z);
                markTileDirty(coord.x + 1, coord.z);
                markTileDirty(coord.x, coord.z - 1);
                markTileDirty(coord.x, coord.z + 1);
            });

        holeBrushAppliedToken = dispatcher.subscribe<events::holeBrush::HoleBrushAppliedNotification>(
            [this](const events::holeBrush::HoleBrushAppliedNotification& notif)
            {
                if (!navmeshProvider->hasNavmesh() && !worldBake)
                    return;
                auto coord = worldToTileCoord(notif.position);
                markTileDirty(coord.x, coord.z);
                markTileDirty(coord.x - 1, coord.z);
                markTileDirty(coord.x + 1, coord.z);
                markTileDirty(coord.x, coord.z - 1);
                markTileDirty(coord.x, coord.z + 1);
            });

        // Sector-driven navmesh pre-loading
        sectorAboutToLoadToken = dispatcher.subscribe<::events::world::SectorAboutToLoadNotification>(
            [this](const ::events::world::SectorAboutToLoadNotification& notif)
            {
                // VK-1599: navmesh tiles are refcounted per sector, and every grid covers the same
                // ground - so only the primary grid drives them. Without this, a clutter sector
                // leaving would release tiles the landmark grid is still standing on.
                if (!notif.drivesWorldSystems)
                    return;
                if (!streamer.isEnabled())
                    return;
                prioritizeTilesForBounds(notif.coord, notif.boundsMin, notif.boundsMax);
            });

        // Coordinated unload
        sectorUnloadedToken = dispatcher.subscribe<::events::world::SectorUnloadedNotification>(
            [this](const ::events::world::SectorUnloadedNotification& notif)
            {
                if (!notif.drivesWorldSystems)
                    return;
                if (!streamer.isEnabled())
                    return;
                float sectorSize = notif.sectorConfig.sectorWorldSize;
                glm::vec3 boundsMin(
                    static_cast<float>(notif.coord.x) * sectorSize, -1000.0f,
                    static_cast<float>(notif.coord.z) * sectorSize);
                glm::vec3 boundsMax(
                    static_cast<float>(notif.coord.x + 1) * sectorSize, 1000.0f,
                    static_cast<float>(notif.coord.z + 1) * sectorSize);
                releaseTilesForSector(notif.coord, boundsMin, boundsMax);
            });
    }

    void NavmeshTileManager::unregisterEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (brushAppliedToken.isValid())
            dispatcher.unsubscribe(brushAppliedToken);
        if (holeBrushAppliedToken.isValid())
            dispatcher.unsubscribe(holeBrushAppliedToken);
        if (sectorAboutToLoadToken.isValid())
            dispatcher.unsubscribe(sectorAboutToLoadToken);
        if (sectorUnloadedToken.isValid())
            dispatcher.unsubscribe(sectorUnloadedToken);
    }

    navigation::NavmeshTileCoord NavmeshTileManager::worldToTileCoord(const glm::vec3& worldPos) const
    {
        float tileWorldSize = bakeSettings.tileSize * bakeSettings.cellSize;
        return {
            static_cast<int32_t>(std::floor(worldPos.x / tileWorldSize)),
            static_cast<int32_t>(std::floor(worldPos.z / tileWorldSize))
        };
    }

    void NavmeshTileManager::setPlayModeActive(bool active)
    {
        if (active == playModeActive)
            return;
        playModeActive = active;
        const std::string directory = tileCache ? tileCache->getDirectory() : std::string{};
        if (active)
        {
            editsBeforePlay = {directory, dirtyTiles};
            for (const auto& pending : pendingTileBakes) // a load drops their results
            {
                if (pending.worldBakeId == 0)
                    editsBeforePlay.tiles.insert(pending.coord);
            }
            return;
        }

        // Stop has restored the scene by now. When it loaded the navmesh again, no tile of Play is left.
        markTilesDirty(tilesOfPlay);
        const EditsBeforePlay edits = std::exchange(editsBeforePlay, {});
        if (isSameFolder(edits.directory, directory))
            markTilesDirty(edits.tiles);
    }

    void NavmeshTileManager::markTileDirty(int tileX, int tileZ)
    {
        dirtyTiles.insert({tileX, tileZ});
        if (!worldBake)
            return;

        // Its tiles can have another size.
        const auto bounds = navigation::computeTileBounds({tileX, tileZ}, bakeSettings, -1000.0f, 1000.0f);
        const auto changed = tilesTouching(bounds.min, bounds.max, worldBake->settings);
        worldBake->changedTiles.insert(changed.begin(), changed.end());
    }

    void NavmeshTileManager::markTilesDirty(const TileCoordSet& tiles)
    {
        for (const auto& coord : tiles)
            markTileDirty(coord.x, coord.z);
    }

    void NavmeshTileManager::markAreaDirty(const glm::vec3& boundsMin, const glm::vec3& boundsMax)
    {
        // Such a position has no tile, and its cast to a tile number is undefined.
        if (!std::isfinite(boundsMin.x) || !std::isfinite(boundsMin.z) || !std::isfinite(boundsMax.x) ||
            !std::isfinite(boundsMax.z))
            return;

        const auto mark = [&](const types::NavmeshBakeSettings& settings, TileCoordSet& tiles)
        {
            const auto reach = navigation::expandBoundsForOverlap({boundsMin, boundsMax}, settings);
            const auto touched = tilesTouching(reach.min, reach.max, settings);
            tiles.insert(touched.begin(), touched.end());
        };
        mark(bakeSettings, dirtyTiles);
        if (worldBake)
            mark(worldBake->settings, worldBake->changedTiles);
    }

    bool NavmeshTileManager::collectWholeTile(const navigation::NavmeshTileBounds& bounds,
                                              navigation::NavmeshInputGeometry& outGeometry) const
    {
        if (isAreaLoaded && !isAreaLoaded(navigation::expandBoundsForOverlap(bounds, bakeSettings)))
            return false;
        collectTileGeometry(bounds, bakeSettings, outGeometry);
        return outGeometry.unreadableTerrainTiles == 0;
    }

    navigation::NavmeshOffMeshConnections NavmeshTileManager::collectLiveLinks(
        const navigation::NavmeshTileCoord& coord, const navigation::NavmeshTileBounds& bounds) const
    {
        navigation::NavmeshOffMeshConnections result;
        if (collectOffMeshLinks)
            result = collectOffMeshLinks(bounds, bakeSettings);
        std::ranges::copy_if(generatedLinks, std::back_inserter(result.connections),
                             [&](const auto& link) { return worldToTileCoord(link.start) == coord; });
        return result;
    }

    std::optional<navigation::NavmeshTileCoord> NavmeshTileManager::nextDirtyTile() const
    {
        const auto now = std::chrono::steady_clock::now();
        std::optional<navigation::NavmeshTileCoord> next;
        auto nextDue = std::chrono::steady_clock::time_point::max();
        for (const auto& coord : dirtyTiles)
        {
            if (isBeingBuilt(coord))
                continue;
            const auto waiting = groundRetryAt.find(coord);
            if (waiting == groundRetryAt.end())
                return coord;
            if (waiting->second <= now && waiting->second < nextDue)
            {
                next = coord;
                nextDue = waiting->second;
            }
        }
        return next;
    }

    bool NavmeshTileManager::bakeSingleTile(int tileX, int tileZ)
    {
        if (!navmeshProvider->hasNavmesh())
            return false;

        navigation::NavmeshTileCoord coord{tileX, tileZ};
        auto bounds = navigation::computeTileBounds(coord, bakeSettings, -1000.0f, 1000.0f);

        navigation::NavmeshInputGeometry geometry;
        if (!collectWholeTile(bounds, geometry))
        {
            vfLogWarning("NavmeshService: tile ({}, {}) was not baked: some of its ground is not loaded, or cannot be read",
                         tileX, tileZ);
            return false;
        }

        if (geometry.isEmpty())
        {
            dirtyTiles.erase(coord);
            applyLiveTile({.coord = coord, .saveToCache = !playModeActive, .isOfPlay = playModeActive});
            return true;
        }

        const auto offMeshLinks = collectLiveLinks(coord, bounds);

        std::vector<navigation::NavmeshAreaModifier> areaModifiers;
        if (collectAreaModifiers)
            areaModifiers = collectAreaModifiers(bounds);

        auto tileData = navmeshProvider->buildSingleTile(tileX, tileZ, geometry, bakeSettings, offMeshLinks, areaModifiers);
        if (tileData.buildFailed)
            return false;

        CompletedTileBake baked{.coord = coord, .saveToCache = !playModeActive, .isOfPlay = playModeActive,
                                .tileData = std::move(tileData)};
        if (baked.saveToCache && !baked.tileData.data.empty())
            baked.coarseVersions = buildCoarseVersions(coord, geometry, bakeSettings, offMeshLinks, areaModifiers);
        dirtyTiles.erase(coord);
        applyLiveTile(baked);
        return true;
    }

    bool NavmeshTileManager::saveNavmeshTiled(const std::string& directory)
    {
        if (!navmeshProvider->hasNavmesh())
            return false;
        if (worldBake)
        {
            vfLogWarning("NavmeshService: the navmesh was not saved, a world navmesh bake is running");
            return false;
        }

        if (!tileCache && (playModeActive || !tilesOfPlay.empty()))
        {
            vfLogWarning("NavmeshService: the navmesh was not saved: it has no files yet, and Play changes it in memory. Save it "
                         "after Stop, when its tiles are built again.");
            return false;
        }

        const auto residentTiles = navmeshProvider->serializeNavmesh();
        // As the user baked it: not with less detail because it is far away, and not from the scene of Play.
        const auto isAuthored = [this](const navigation::NavmeshTileCoord& coord)
        {
            const auto lod = streamer.getLoadedTileLods().find(coord);
            return (lod == streamer.getLoadedTileLods().end() || lod->second == 0) && !tilesOfPlay.contains(coord);
        };

        // The files are all of a navmesh that streams, and what is in memory is only a part of it.
        std::unique_ptr<navigation::NavmeshTileCache> staged;
        if (!tileCache || !isSameFolder(tileCache->getDirectory(), directory))
        {
            staged = navigation::NavmeshTileCache::createStaged(directory);
            const auto isInMemory = [&](const navigation::NavmeshTileCoord& coord)
            {
                return isAuthored(coord) && std::ranges::any_of(residentTiles, [&](const auto& tile)
                {
                    return tile.x == coord.x && tile.y == coord.z;
                });
            };
            if (!staged || (tileCache && !copyTilesInUse(*staged, isInMemory)))
                return false;
        }

        // Every write swaps one whole file, and a tile that the index does not list yet is not looked at. So a crash here
        // leaves a complete navmesh, in a new set and in the one in use.
        navigation::NavmeshTileCache& target = staged ? *staged : *tileCache;
        for (const auto& tile : residentTiles)
        {
            const navigation::NavmeshTileCoord coord{tile.x, tile.y};
            // Its bytes tell nothing: Detour links a tile in place.
            const bool isWritten = target.hasTile(coord) && target.hasTileFile(coord) && !outdatedFiles.contains(coord);
            if (isWritten || !isAuthored(coord))
                continue;
            if (!target.saveTile(coord, tile) || !saveLodVariants(target, coord))
                return false;
            if (!staged)
                outdatedFiles.erase(coord);
        }

        const auto streaming = toIndexStreamingSettings(streamer.getConfig(), streamer.isEnabled());
        if (staged)
        {
            navigation::NavmeshTileIndex index;
            index.settings = bakeSettings;
            index.streaming = streaming;
            index.generatedLinks = generatedLinks;
            if (!staged->commit(std::move(index)))
                return false;
            tileCache = std::move(staged);
            outdatedFiles.clear();
        }
        else
        {
            bool isComplete = true;
            tileCache->forEachTile([&](const navigation::NavmeshTileCoord& coord)
            {
                if (tileCache->hasTileFile(coord) && !outdatedFiles.contains(coord))
                    return;
                isComplete = false;
                vfLogError("NavmeshService: the navmesh was not saved: the file of its tile ({}, {}) is gone or out of date. "
                           "Bake it again.", coord.x, coord.z);
            });
            if (!isComplete || !tileCache->saveStreaming(streaming))
                return false;
        }

        allTilesResident = false;
        streamer.setTileCache(tileCache.get());
        streamer.setProvider(navmeshProvider);
        streamer.setSettings(bakeSettings);
        streamer.setLodConfig(bakeSettings.lodConfig);
        // The tiles of a scene bake are new to the streamer. Now that they have files it may unload them.
        for (const auto& tile : residentTiles)
        {
            if (!streamer.isTileLoaded({tile.x, tile.y}))
                streamer.markTileLoaded({tile.x, tile.y});
        }

        vfLogInfo("NavmeshService: Saved {} tiles to {}", tileCache->getTileCount(), directory);
        return true;
    }

    bool NavmeshTileManager::copyTilesInUse(
        navigation::NavmeshTileCache& target,
        const std::function<bool(const navigation::NavmeshTileCoord&)>& isInMemory) const
    {
        std::vector<navigation::NavmeshTileCoord> coords;
        tileCache->forEachTile([&coords](const navigation::NavmeshTileCoord& coord) { coords.push_back(coord); });
        for (const auto& coord : coords)
        {
            navigation::NavmeshTileData tile;
            if (outdatedFiles.contains(coord) || !tileCache->loadTile(coord, tile))
            {
                if (isInMemory(coord))
                    continue;
                vfLogError("NavmeshService: the navmesh was not saved: the file of its tile ({}, {}) cannot be read or is out "
                           "of date. Bake it again.", coord.x, coord.z);
                return false;
            }
            if (!target.saveTile(coord, tile))
                return false;

            for (uint8_t lod = 1; lod < bakeSettings.lodConfig.lodCount; ++lod)
            {
                const navigation::NavmeshTileLodKey lodKey{coord.x, coord.z, lod};
                navigation::NavmeshTileData lodTile;
                if (tileCache->loadTile(lodKey, lodTile) && !target.saveTile(lodKey, lodTile))
                    return false;
            }
        }
        return true;
    }

    std::vector<navigation::NavmeshTileData> NavmeshTileManager::buildCoarseVersions(
        const navigation::NavmeshTileCoord& coord, const navigation::NavmeshInputGeometry& geometry,
        const types::NavmeshBakeSettings& settings, const navigation::NavmeshOffMeshConnections& offMeshLinks,
        const std::vector<navigation::NavmeshAreaModifier>& areaModifiers) const
    {
        std::vector<navigation::NavmeshTileData> result;
        for (uint8_t lod = 1; lod < settings.lodConfig.lodCount; ++lod)
        {
            auto tile = navmeshProvider->buildSingleTile(coord.x, coord.z, geometry, settings, offMeshLinks,
                                                         areaModifiers, lod);
            if (tile.data.empty())
                continue; // the streamer uses LOD 0 there
            tile.lod = lod;
            result.push_back(std::move(tile));
        }
        return result;
    }

    bool NavmeshTileManager::saveLodVariants(navigation::NavmeshTileCache& cache,
                                             const navigation::NavmeshTileCoord& coord)
    {
        if (bakeSettings.lodConfig.lodCount <= 1 || !collectTileGeometry)
            return true;

        auto bounds = navigation::computeTileBounds(coord, bakeSettings, -1000.0f, 1000.0f);

        navigation::NavmeshInputGeometry geometry;
        if (!collectWholeTile(bounds, geometry) || geometry.isEmpty())
            return true;

        const auto offMeshLinks = collectLiveLinks(coord, bounds);

        std::vector<navigation::NavmeshAreaModifier> areaModifiers;
        if (collectAreaModifiers)
            areaModifiers = collectAreaModifiers(bounds);

        return saveCoarseVersions(cache, coord,
                                  buildCoarseVersions(coord, geometry, bakeSettings, offMeshLinks, areaModifiers));
    }

    bool NavmeshTileManager::loadNavmeshTiled(const std::string& directory, types::NavmeshBakeSettings& outSettings)
    {
        auto loadedCache = std::make_unique<navigation::NavmeshTileCache>(directory);

        // Shipped builds read tiles from the pak; nothing can be written back
        if (resource::VirtualFileSystem::instance().isArchiveMode())
            saveOnDemandToCache = false;

        navigation::NavmeshTileIndex index;
        if (!loadedCache->loadIndex(index))
        {
            vfLogError("NavmeshService: Failed to load navmesh tile index from {}", directory);
            return false;
        }

        if (!navmeshProvider->initTiledNavmesh(index.settings, index.boundsMin, index.boundsMax))
        {
            vfLogError("NavmeshService: Failed to init tiled navmesh");
            return false;
        }
        outSettings = index.settings;
        generatedLinks = std::move(index.generatedLinks);
        tiledNavmeshInitialized = true;
        allTilesResident = false;
        dropLiveTileWork();

        // The navmesh is empty now, also when these tiles were in it a moment ago (Stop loads the scene again).
        streamer.clear();
        tileCache = std::move(loadedCache);
        streamer.setTileCache(tileCache.get());
        streamer.setProvider(navmeshProvider);
        streamer.setSettings(index.settings);
        streamer.setLodConfig(index.settings.lodConfig);
        streamer.setConfig(toStreamingConfig(index.streaming));
        streamer.setMaxResidentTiles(navmeshProvider->getMaxResidentTiles());

        const bool streamingOn = index.streaming.enabled != 0;
        streamer.setEnabled(streamingOn);

        if (streamingOn)
        {
            // Deferred load: tiles stream in around camera/invokers/sectors.
            // The first updateStreaming() pulls a larger burst so the spawn
            // area isn't empty for the opening frames.
            initialLoadBurst = INITIAL_STREAM_LOAD_BURST;
            vfLogInfo("NavmeshService: Tiled navmesh ready, streaming {} tiles on demand from {}",
                      index.tileCoords.size(), directory);
        }
        else
        {
            int loadedCount = 0;
            for (const auto& coord : index.tileCoords)
            {
                navigation::NavmeshTileData tileData;
                if (tileCache->loadTile(coord, tileData))
                {
                    if (navmeshProvider->addNavmeshTile(tileData))
                    {
                        loadedCount++;
                        streamer.markTileLoaded(coord);
                    }
                }
            }
            vfLogInfo("NavmeshService: Loaded {} / {} tiles from {}", loadedCount, index.tileCoords.size(), directory);
        }

        auto& dispatcher = ::events::EventDispatcher::instance();
        events::navmesh::NavmeshBakeCompleteNotification notification;
        notification.success = true;
        notification.message = streamingOn ? "Tiled navmesh loaded (streaming)" : "Tiled navmesh loaded";
        dispatcher.publish(notification);

        return true;
    }

    int NavmeshTileManager::loadAllTilesFromCache()
    {
        if (!tileCache)
            return 0;

        int loadedCount = 0;
        auto& dispatcher = ::events::EventDispatcher::instance();

        tileCache->forEachTile([&](const navigation::NavmeshTileCoord& coord)
        {
            if (streamer.isTileLoaded(coord))
                return;

            navigation::NavmeshTileData tileData;
            if (tileCache->loadTile(coord, tileData) && navmeshProvider->addNavmeshTile(tileData))
            {
                streamer.markTileLoaded(coord);
                loadedCount++;

                events::navmesh::NavmeshTileLoadedNotification notif;
                notif.tileX = coord.x;
                notif.tileZ = coord.z;
                dispatcher.publish(notif);
            }
        });

        if (loadedCount > 0)
            vfLogInfo("NavmeshService: Loaded {} remaining tiles from cache", loadedCount);
        return loadedCount;
    }

    void NavmeshTileManager::setInvokerSources(std::vector<StreamingSource> sources)
    {
        invokerSources = std::move(sources);
    }

    void NavmeshTileManager::detachFiles()
    {
        clear();
        allTilesResident = true;
    }

    void NavmeshTileManager::submitTileBake(const navigation::NavmeshTileCoord& coord,
                                            navigation::NavmeshInputGeometry geometry,
                                            navigation::NavmeshOffMeshConnections offMeshLinks,
                                            std::vector<navigation::NavmeshAreaModifier> areaModifiers,
                                            const types::NavmeshBakeSettings& settings, uint32_t worldBakeId,
                                            bool saveToCache, threading::JobPriority priority)
    {
        // Bake off the main thread; deliver the result to completedBakes so the main thread
        // applies it (navmesh structure + event dispatch are main-thread-only). No future polling.
        auto handle = threading::JobSystem::instance().submitJob(
            [this, coord, saveToCache, isOfPlay = playModeActive, worldBakeId, geom = std::move(geometry), settings,
             links = std::move(offMeshLinks), mods = std::move(areaModifiers)]()
            {
                // Must not let an exception escape onto the worker thread (submitJob does not
                // guard fn, and an unfinished handle would hang clear()).
                CompletedTileBake baked{.coord = coord, .saveToCache = saveToCache, .isOfPlay = isOfPlay,
                                        .worldBakeId = worldBakeId};
                try
                {
                    baked.tileData = navmeshProvider->buildSingleTile(coord.x, coord.z, geom, settings, links, mods);
                    if (saveToCache && !baked.tileData.data.empty())
                        baked.coarseVersions = buildCoarseVersions(coord, geom, settings, links, mods);
                }
                catch (const std::exception& e)
                {
                    vfLogError("NavmeshTileManager: tile bake ({}, {}) failed: {}", coord.x, coord.z, e.what());
                    baked.tileData.buildFailed = true;
                }
                std::lock_guard<std::mutex> lock(completedBakesMutex);
                completedBakes.push_back(std::move(baked));
            }, priority);

        pendingTileBakes.push_back({coord, std::move(handle), worldBakeId});
    }

    // === Whole-world bake ===

    bool NavmeshTileManager::beginWorldBake(const types::NavmeshBakeSettings& settings, const std::string& directory)
    {
        auto tiles = navigation::NavmeshTileCache::createStaged(directory);
        if (!tiles)
            return false;

        worldBake.emplace();
        worldBake->id = ++lastWorldBakeId;
        worldBake->settings = settings;
        worldBake->tiles = std::move(tiles);
        return true;
    }

    std::vector<navigation::NavmeshTileCoord> NavmeshTileManager::computeWorldBakeTiles(
        const glm::vec3& boundsMin, const glm::vec3& boundsMax) const
    {
        return worldBake ? tilesTouching(boundsMin, boundsMax, worldBake->settings)
                         : std::vector<navigation::NavmeshTileCoord>{};
    }

    bool NavmeshTileManager::submitWorldBakeTile(const navigation::NavmeshTileCoord& coord)
    {
        if (!worldBake || !collectTileGeometry)
            return false;

        worldBake->changedTiles.erase(coord);
        const auto& settings = worldBake->settings;
        auto bounds = navigation::computeTileBounds(coord, settings, -1000.0f, 1000.0f);

        // The baker holds the sectors around it in memory, so only its ground can be missing.
        navigation::NavmeshInputGeometry geometry;
        collectTileGeometry(bounds, settings, geometry);
        if (geometry.unreadableTerrainTiles > 0)
        {
            ++worldBake->tilesWithoutGround;
            return false;
        }
        if (geometry.isEmpty())
            return false;

        navigation::NavmeshOffMeshConnections offMeshLinks;
        if (collectOffMeshLinks)
            offMeshLinks = collectOffMeshLinks(bounds, settings);

        std::vector<navigation::NavmeshAreaModifier> areaModifiers;
        if (collectAreaModifiers)
            areaModifiers = collectAreaModifiers(bounds);

        submitTileBake(coord, std::move(geometry), std::move(offMeshLinks), std::move(areaModifiers), settings,
                       worldBake->id, true, threading::JobPriority::LOW);
        return true;
    }

    int NavmeshTileManager::getPendingWorldBakeCount() const
    {
        return worldBake ? static_cast<int>(std::ranges::count(pendingTileBakes, worldBake->id, &PendingTileBake::worldBakeId))
                         : 0;
    }

    void NavmeshTileManager::storeWorldBakeTile(const CompletedTileBake& baked)
    {
        if (!worldBake || worldBake->id != baked.worldBakeId)
            return; // that bake was stopped

        const bool nothingToWalkOn = !baked.tileData.buildFailed && baked.tileData.data.empty();
        if (baked.tileData.buildFailed ||
            (!nothingToWalkOn && (!worldBake->tiles->saveTile(baked.coord, baked.tileData) ||
                                  !saveCoarseVersions(*worldBake->tiles, baked.coord, baked.coarseVersions))))
            ++worldBake->failedTiles;
    }

    std::string NavmeshTileManager::getWorldBakeProblem() const
    {
        if (!worldBake)
            return "No world navmesh bake is running";
        if (worldBake->tilesWithoutGround > 0)
        {
            return std::format("{} navmesh tile(s) lie on terrain that cannot be read (see the log)",
                               worldBake->tilesWithoutGround);
        }
        if (worldBake->failedTiles > 0)
            return std::format("{} navmesh tile(s) could not be baked or saved (see the log)", worldBake->failedTiles);
        return {};
    }

    std::string NavmeshTileManager::commitWorldBake()
    {
        if (std::string problem = getWorldBakeProblem(); !problem.empty())
            return problem;
        if (worldBake->tiles->getTileCount() == 0)
            return "Nothing in the world can be walked on, so there is no navmesh to save";

        navigation::NavmeshTileIndex index;
        index.settings = worldBake->settings;
        // A world bake exists to be streamed. The user can turn it off in the Navigation window afterwards.
        index.streaming = toIndexStreamingSettings(streamer.getConfig(), true);
        return worldBake->tiles->commit(std::move(index)) ? std::string{}
                                                          : "The new navmesh could not be saved (see the log)";
    }

    NavmeshTileManager::TileCoordSet NavmeshTileManager::endWorldBake()
    {
        TileCoordSet changedTiles;
        if (worldBake)
            changedTiles = std::move(worldBake->changedTiles);
        worldBake.reset();
        return changedTiles;
    }

    void NavmeshTileManager::ensureTiledNavmeshInitialized()
    {
        if (tiledNavmeshInitialized || navmeshProvider->hasNavmesh())
        {
            tiledNavmeshInitialized = true;
            return;
        }

        glm::vec3 boundsMin{-10000.0f, -1000.0f, -10000.0f};
        glm::vec3 boundsMax{10000.0f, 1000.0f, 10000.0f};
        if (navmeshProvider->initTiledNavmesh(bakeSettings, boundsMin, boundsMax))
        {
            tiledNavmeshInitialized = true;
            streamer.setProvider(navmeshProvider);
            streamer.setSettings(bakeSettings);
            streamer.setLodConfig(bakeSettings.lodConfig);
            streamer.setMaxResidentTiles(navmeshProvider->getMaxResidentTiles());
            streamer.setEnabled(true);
        }
    }

    StreamingResult NavmeshTileManager::updateStreaming()
    {
        StreamingResult result;

        if (!streamer.isEnabled() || allTilesResident)
            return result;

        // Process sector-driven tile requests with priority before normal streaming
        processSectorTileRequests();

        // One-shot burst after a deferred (streaming) load: raise the per-frame
        // load cap once so the area around the first sources fills immediately
        ::events::navmesh::NavmeshStreamingConfig savedConfig;
        const bool burst = initialLoadBurst > 0;
        if (burst)
        {
            savedConfig = streamer.getConfig();
            auto boosted = savedConfig;
            boosted.maxLoadsPerFrame = initialLoadBurst;
            streamer.setConfig(boosted);
            initialLoadBurst = 0;
        }

        if (!invokerSources.empty())
        {
            std::vector<navigation::NavmeshTileCoord> needGeneration;
            streamer.update(invokerSources, result.loaded, result.unloaded, needGeneration);

            for (const auto& coord : needGeneration)
                pendingGenerationTiles.insert(coord);
        }
        else
        {
            streamer.update(lastCameraPos, result.loaded, result.unloaded);
        }

        if (burst)
            streamer.setConfig(savedConfig);

        auto& dispatcher = ::events::EventDispatcher::instance();

        for (const auto& coord : result.loaded)
        {
            events::navmesh::NavmeshTileLoadedNotification notif;
            notif.tileX = coord.x;
            notif.tileZ = coord.z;
            dispatcher.publish(notif);
        }

        for (const auto& coord : result.unloaded)
        {
            events::navmesh::NavmeshTileUnloadedNotification notif;
            notif.tileX = coord.x;
            notif.tileZ = coord.z;
            dispatcher.publish(notif);
        }

        return result;
    }

    bool NavmeshTileManager::canSubmitLiveTile() const
    {
        return std::ranges::count(pendingTileBakes, 0u, &PendingTileBake::worldBakeId) < MAX_TILE_BAKES_PER_FRAME;
    }

    bool NavmeshTileManager::isBeingBuilt(const navigation::NavmeshTileCoord& coord) const
    {
        return std::ranges::any_of(pendingTileBakes, [&coord](const PendingTileBake& pending)
        {
            return pending.worldBakeId == 0 && pending.coord == coord;
        });
    }

    void NavmeshTileManager::processOnDemandGeneration()
    {
        if (pendingGenerationTiles.empty() || !collectTileGeometry)
            return;

        const auto now = std::chrono::steady_clock::now();
        std::erase_if(generationRetryAt, [now](const auto& item) { return item.second <= now; });

        int submitted = 0;
        auto it = pendingGenerationTiles.begin();
        while (it != pendingGenerationTiles.end() && submitted < MAX_TILE_BAKES_PER_FRAME)
        {
            if (!canSubmitLiveTile())
                break;

            navigation::NavmeshTileCoord coord = *it;
            it = pendingGenerationTiles.erase(it);
            // The streamer asks in every frame for a tile that is not there, also for one that has no ground to walk on.
            if (!generationRetryAt.try_emplace(coord, now + GROUND_RETRY_DELAY).second)
                continue;
            ++submitted; // a look costs as much as a bake that starts

            auto bounds = navigation::computeTileBounds(coord, bakeSettings, -1000.0f, 1000.0f);

            navigation::NavmeshInputGeometry geometry;
            if (!collectWholeTile(bounds, geometry) || geometry.isEmpty())
                continue;

            auto offMeshLinks = collectLiveLinks(coord, bounds);

            std::vector<navigation::NavmeshAreaModifier> areaModifiers;
            if (collectAreaModifiers)
                areaModifiers = collectAreaModifiers(bounds);

            submitTileBake(coord, std::move(geometry), std::move(offMeshLinks), std::move(areaModifiers), bakeSettings, 0,
                           saveOnDemandToCache && !playModeActive, threading::JobPriority::LOW);
        }
    }

    void NavmeshTileManager::processDirtyTiles()
    {
        if (dirtyTiles.empty())
            return;
        // Marked for a world bake, or for a navmesh that is gone.
        if (!navmeshProvider->hasNavmesh())
        {
            dirtyTiles.clear();
            return;
        }

        pollTileBakeCompletions();

        int submitted = 0;
        while (submitted < MAX_TILE_BAKES_PER_FRAME && canSubmitLiveTile())
        {
            const auto next = nextDirtyTile();
            if (!next)
                break;
            const navigation::NavmeshTileCoord coord = *next;

            auto bounds = navigation::computeTileBounds(coord, bakeSettings, -1000.0f, 1000.0f);

            navigation::NavmeshInputGeometry geometry;
            if (!collectWholeTile(bounds, geometry))
            {
                groundRetryAt[coord] = std::chrono::steady_clock::now() + GROUND_RETRY_DELAY;
                ++submitted;
                continue; // stays dirty
            }
            dirtyTiles.erase(coord);
            groundRetryAt.erase(coord);

            if (geometry.isEmpty())
            {
                applyLiveTile({.coord = coord, .saveToCache = !playModeActive, .isOfPlay = playModeActive});
                continue;
            }

            auto offMeshLinks = collectLiveLinks(coord, bounds);

            std::vector<navigation::NavmeshAreaModifier> areaModifiers;
            if (collectAreaModifiers)
                areaModifiers = collectAreaModifiers(bounds);

            // VK-1422: never persist runtime rebuilds (e.g. obstacle carving) to the authored
            // .vfNavTile assets during play — they live in-memory for the play session only.
            submitTileBake(coord, std::move(geometry), std::move(offMeshLinks), std::move(areaModifiers), bakeSettings, 0,
                           !playModeActive, threading::JobPriority::NORMAL);
            submitted++;
        }
    }

    void NavmeshTileManager::pollTileBakeCompletions()
    {
        // Reap finished jobs so pendingTileBakes reflects only in-flight bakes (drives throttling). Before the results
        // are taken: whoever sees no bake in flight may rely on having all of them.
        std::erase_if(pendingTileBakes, [](const PendingTileBake& p) { return p.handle.isComplete(); });

        // Drain results produced by bake worker threads and apply them on the main thread
        // (addNavmeshTile / tile cache / event dispatch are all main-thread-only).
        std::vector<CompletedTileBake> drained;
        {
            std::lock_guard<std::mutex> lock(completedBakesMutex);
            drained.swap(completedBakes);
        }

        for (const auto& baked : drained)
        {
            if (baked.worldBakeId != 0)
                storeWorldBakeTile(baked);
            else
                applyLiveTile(baked);
        }

        if (tileCache)
            tileCache->saveIndexIfChanged();
    }

    void NavmeshTileManager::applyLiveTile(const CompletedTileBake& baked)
    {
        const auto& coord = baked.coord;
        if (baked.tileData.buildFailed)
            return;
        if (baked.isOfPlay)
        {
            tilesOfPlay.insert(coord);
            if (!playModeActive)
                dirtyTiles.insert(coord); // Stop came before the result
        }
        else
        {
            tilesOfPlay.erase(coord);
        }

        if (baked.tileData.data.empty())
        {
            // Nothing there can be walked on any more: a wall stands on all of it, or its ground is gone.
            if (tileCache && baked.saveToCache)
                tileCache->removeTile(coord);
            if (!navmeshProvider->removeNavmeshTile(coord.x, coord.z))
                return;
        }
        else
        {
            navmeshProvider->addNavmeshTile(baked.tileData);

            // Mark as loaded in streamer (for on-demand generated tiles)
            if (!streamer.isTileLoaded(coord))
                streamer.markTileGenerated(coord);

            if (tileCache && baked.saveToCache)
            {
                if (tileCache->saveTile(coord, baked.tileData))
                {
                    outdatedFiles.erase(coord);
                    saveCoarseVersions(*tileCache, coord, baked.coarseVersions); // LOD 0 stands in for one that fails
                }
                else
                {
                    outdatedFiles.insert(coord);
                    dirtyTiles.insert(coord);
                    groundRetryAt[coord] = std::chrono::steady_clock::now() + WRITE_RETRY_DELAY;
                }
            }
        }

        events::navmesh::NavmeshTileUpdatedNotification notif;
        notif.tileX = coord.x;
        notif.tileZ = coord.z;
        ::events::EventDispatcher::instance().publish(notif);
    }

    void NavmeshTileManager::dropLiveTileWork()
    {
        for (auto& pending : pendingTileBakes)
            pending.handle.wait();
        {
            std::lock_guard<std::mutex> lock(completedBakesMutex);
            std::erase_if(completedBakes, [](const CompletedTileBake& baked) { return baked.worldBakeId == 0; });
        }
        std::erase_if(pendingTileBakes, [](const PendingTileBake& p) { return p.worldBakeId == 0; });
        dirtyTiles.clear();
        outdatedFiles.clear();
        tilesOfPlay.clear();
        groundRetryAt.clear();
        generationRetryAt.clear();
        pendingGenerationTiles.clear();
    }

    void NavmeshTileManager::clear()
    {
        worldBake.reset();
        dropLiveTileWork();
        pendingSectorTileRequests.clear();
        tileSectors.clear();
        invokerSources.clear();
        initialLoadBurst = 0;
        generatedLinks.clear();
        tiledNavmeshInitialized = false;
        allTilesResident = false;
        streamer.clear();
        streamer.setTileCache(nullptr);
        tileCache.reset();
    }

    std::vector<navigation::NavmeshTileCoord> NavmeshTileManager::computeTilesForBounds(
        const glm::vec3& boundsMin, const glm::vec3& boundsMax) const
    {
        return tilesTouching(boundsMin, boundsMax, bakeSettings);
    }

    void NavmeshTileManager::prioritizeTilesForBounds(const world::SectorCoord& sectorCoord,
                                                       const glm::vec3& boundsMin,
                                                       const glm::vec3& boundsMax)
    {
        auto tiles = computeTilesForBounds(boundsMin, boundsMax);

        SectorTileRequest request;
        request.sectorCoord = sectorCoord;

        for (const auto& coord : tiles)
        {
            tileSectors[coord].insert(sectorCoord);

            if (!streamer.isTileLoaded(coord))
                request.tileCoords.push_back(coord);
        }

        if (!request.tileCoords.empty())
            pendingSectorTileRequests.push_back(std::move(request));
    }

    void NavmeshTileManager::processSectorTileRequests()
    {
        if (pendingSectorTileRequests.empty() || !tileCache)
            return;

        int loaded = 0;
        auto& dispatcher = ::events::EventDispatcher::instance();

        auto it = pendingSectorTileRequests.begin();
        while (it != pendingSectorTileRequests.end() && loaded < MAX_SECTOR_TILE_LOADS_PER_FRAME)
        {
            auto& request = *it;
            auto tileIt = request.tileCoords.begin();

            while (tileIt != request.tileCoords.end() && loaded < MAX_SECTOR_TILE_LOADS_PER_FRAME)
            {
                const auto& coord = *tileIt;

                if (streamer.isTileLoaded(coord))
                {
                    tileIt = request.tileCoords.erase(tileIt);
                    continue;
                }

                navigation::NavmeshTileData tileData;
                if (tileCache->loadTile(coord, tileData))
                {
                    if (navmeshProvider->addNavmeshTile(tileData))
                    {
                        streamer.markTileLoaded(coord);
                        loaded++;

                        events::navmesh::NavmeshTileLoadedNotification notif;
                        notif.tileX = coord.x;
                        notif.tileZ = coord.z;
                        dispatcher.publish(notif);
                    }
                    tileIt = request.tileCoords.erase(tileIt);
                }
                else
                {
                    // Not in cache — queue for on-demand generation
                    pendingGenerationTiles.insert(coord);
                    tileIt = request.tileCoords.erase(tileIt);
                }
            }

            if (request.tileCoords.empty())
                it = pendingSectorTileRequests.erase(it);
            else
                ++it;
        }
    }

    void NavmeshTileManager::releaseTilesForSector(const world::SectorCoord& sectorCoord,
                                                     const glm::vec3& boundsMin,
                                                     const glm::vec3& boundsMax)
    {
        auto tiles = computeTilesForBounds(boundsMin, boundsMax);
        float tileWorldSize = bakeSettings.tileSize * bakeSettings.cellSize;

        auto& dispatcher = ::events::EventDispatcher::instance();

        for (const auto& coord : tiles)
        {
            auto sectorsIt = tileSectors.find(coord);
            if (sectorsIt == tileSectors.end() || sectorsIt->second.erase(sectorCoord) == 0)
                continue;

            if (sectorsIt->second.empty())
            {
                tileSectors.erase(sectorsIt);

                // No sector needs this tile anymore — unload if also outside invoker ranges
                if (streamer.isTileLoaded(coord))
                {
                    bool withinInvoker = false;
                    float cx = (coord.x + 0.5f) * tileWorldSize;
                    float cz = (coord.z + 0.5f) * tileWorldSize;

                    for (const auto& src : invokerSources)
                    {
                        float dx = src.position.x - cx;
                        float dz = src.position.z - cz;
                        float distSq = dx * dx + dz * dz;
                        if (distSq <= src.unloadRadiusSq)
                        {
                            withinInvoker = true;
                            break;
                        }
                    }

                    if (!withinInvoker)
                    {
                        navmeshProvider->removeNavmeshTile(coord.x, coord.z);
                        streamer.markTileUnloaded(coord);

                        events::navmesh::NavmeshTileUnloadedNotification notif;
                        notif.tileX = coord.x;
                        notif.tileZ = coord.z;
                        dispatcher.publish(notif);
                    }
                }
            }
        }
    }
}
