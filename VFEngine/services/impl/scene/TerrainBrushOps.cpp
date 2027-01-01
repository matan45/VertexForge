#include "TerrainService.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/BrushSampler.hpp"
#include "terrain/TerrainHydraulicErosion.hpp"
#include "terrain/WeightBrushApplicator.hpp"
#include "terrain/SurfaceMaskBrushApplicator.hpp"
#include "terrain/HoleBrushApplicator.hpp"
#include "terrain/SegmentCorridor.hpp"
#include "terrain/TerrainSeamColliderTiles.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/terrain/BrushEvents.hpp"
#include "../../events/terrain/PaintBrushEvents.hpp"
#include "../../events/terrain/HoleBrushEvents.hpp"
#include "../../events/terrain/TerrainStrokeEvents.hpp"
#include "../../events/vegetation/VegetationBrushEvents.hpp"
#include "../../events/vegetation/GrassEvents.hpp"
#include "../../events/editor/SculptModeEvents.hpp"
#include "../../events/render/DebugDrawEvents.hpp"
#include "../../events/terrain/PaintModeEvents.hpp"
#include "../../events/terrain/HoleModeEvents.hpp"

#include <algorithm>

namespace services
{
    std::vector<float>& TerrainService::authoritativeHeights(
        terrain::TerrainHeightLayerStore& store, terrain::TerrainTile& tile)
    {
        if (!store.isCovered(tile.coord))
            return tile.heightData; // uncovered: the derived plane IS the authority

        const uint32_t vertCount = tile.config.getVertexCount();
        terrain::BaseHeightBlock* block = store.base(tile.coord);

        // Defensive: coverage is created by the spline apply, which adopts the base first, so a
        // covered tile without a block should be unreachable. Seeding from the live plane here
        // is still the only answer that cannot lose the edit.
        if (!block)
            block = &store.adoptBase(tile.coord, tile.heightData, vertCount);

        // A base outlives its tile, so it can outlive the tile's resolution. Refuse to hand a
        // mis-sized plane to a brush rather than let it resize the array under the mesher.
        if (block->vertexCount != vertCount
            || block->heights.size() != static_cast<size_t>(vertCount) * vertCount)
        {
            return tile.heightData;
        }

        return block->heights;
    }

    uint32_t TerrainService::recomposeAfterAuthoritativeEdit(
        terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& coords)
    {
        if (!grid || coords.empty())
            return 0;

        terrain::TerrainHeightLayerStore& store = grid->getHeightLayers();
        if (store.empty())
            return 0;

        for (const terrain::TileCoord& coord : coords)
        {
            // The ring goes in too: a covered tile's seam values depend on its neighbours, and
            // recomposing it un-welds every seam it shares.
            store.markDerivedStale(coord);
            for (uint8_t i = 0; i < 4; ++i)
            {
                store.markDerivedStale(
                    coord + terrain::TileCoord::getNeighborOffset(static_cast<terrain::TileEdge>(i)));
            }
        }

        // Unbudgeted: this is an explicit user action, and the collider rebuild plus the undo
        // "after" capture that follow both read the derived plane in this same call.
        return grid->recomposeDirtyDerived(0);
    }

    void TerrainService::invalidateHeightLayerTiles(terrain::TerrainGrid& grid, uint64_t layerId)
    {
        terrain::TerrainHeightLayerStore& store = grid.getHeightLayers();

        for (const terrain::HeightLayerRecord& layer : store.layers())
        {
            if (layer.id != layerId)
                continue;

            for (const terrain::TileCoord& coord : layer.affected)
            {
                store.markDerivedStale(coord);
                for (uint8_t i = 0; i < 4; ++i)
                {
                    store.markDerivedStale(
                        coord + terrain::TileCoord::getNeighborOffset(static_cast<terrain::TileEdge>(i)));
                }
            }
            return;
        }
    }

    void TerrainService::invalidateHeightLayerCoords(
        terrain::TerrainGrid& grid,
        const std::unordered_set<terrain::TileCoord, terrain::TileCoordHash>& coords)
    {
        terrain::TerrainHeightLayerStore& store = grid.getHeightLayers();

        for (const terrain::TileCoord& coord : coords)
        {
            store.markDerivedStale(coord);
            for (uint8_t i = 0; i < 4; ++i)
            {
                store.markDerivedStale(
                    coord + terrain::TileCoord::getNeighborOffset(static_cast<terrain::TileEdge>(i)));
            }
        }
    }

    void TerrainService::invalidateHeightLayerReorder(terrain::TerrainGrid& grid, uint64_t movedId,
                                                      size_t lo, size_t hi)
    {
        // The set itself is pure stack arithmetic and lives with the stack, so a CPU-only test can
        // pin the "exactly the shared tiles" rule without constructing a TerrainService. All that
        // is left here is turning changed tiles into stale ones, ring included.
        invalidateHeightLayerCoords(grid, grid.getHeightLayers().reorderImpactSet(movedId, lo, hi));
    }

    bool TerrainService::anyTileCovered(terrain::TerrainGrid* grid,
                                        const std::vector<terrain::TileCoord>& coords)
    {
        if (!grid)
            return false;

        const terrain::TerrainHeightLayerStore& store = grid->getHeightLayers();
        if (store.empty())
            return false;

        return std::any_of(coords.begin(), coords.end(),
                           [&store](const terrain::TileCoord& c) { return store.isCovered(c); });
    }

    void TerrainService::applyBrush(const glm::vec3& worldPosition, float deltaTime, bool invert, bool isFirstApplication)
    {
        if (saveInProgress.load(std::memory_order_acquire))
            return;

        auto& dispatcher = events::EventDispatcher::instance();

        auto targetEntity = dispatcher.query(events::sculpt::GetSculptTargetEntityQuery{});
        if (!targetEntity.has_value())
            return;

        auto gridIt = terrainGrids.find(targetEntity->id);
        if (gridIt == terrainGrids.end())
            return;

        terrain::TerrainGrid* grid = gridIt->second.get();

        auto brushType = dispatcher.query(events::brush::GetBrushTypeQuery{});
        auto brushParams = dispatcher.query(events::brush::GetBrushParamsQuery{});

        // Query stamp data dimensions for GPU params (upload handled by StampImageChangedNotification)
        std::shared_ptr<terrain::HeightmapData> stampData;
        if (brushType == terrain::BrushType::Stamp)
        {
            stampData = dispatcher.query(events::brush::GetStampDataQuery{});
        }

        if (brushType == terrain::BrushType::Flatten)
        {
            if (isFirstApplication)
            {
                flattenTargetCaptured = true;
                flattenTargetHeight = worldPosition.y;
            }
        }
        else
        {
            flattenTargetCaptured = false;
        }

        // Stamp is a one-shot operation per click
        if (brushType == terrain::BrushType::Stamp && !isFirstApplication)
            return;

        // Ramp: two-click workflow
        if (brushType == terrain::BrushType::Ramp)
        {
            if (isFirstApplication)
            {
                if (!rampStartCaptured)
                {
                    rampStartPos = worldPosition;
                    rampStartCaptured = true;
                }
                else
                {
                    // VK-1615: ramp is atomic on the second click -- it mutates, welds
                    // seams and rebuilds colliders in one shot -- so there is no drag
                    // latch to close the stroke. Open and close it here.
                    beginStroke(targetEntity->id, StrokeTool::Ramp, /*isFirstApplication=*/true);
                    applyRamp(*targetEntity, grid, rampStartPos, worldPosition, brushParams);
                    finalizeTerrainStroke();
                    rampStartCaptured = false;
                }
            }
            else if (rampStartCaptured)
            {
                // Draw preview lines while dragging after first click
                float halfWidth = brushParams.rampWidth * 0.5f;
                glm::vec3 dir = worldPosition - rampStartPos;
                glm::vec2 dir2D(dir.x, dir.z);
                float len = glm::length(dir2D);
                if (len > 0.01f)
                {
                    glm::vec2 perp = glm::normalize(glm::vec2(-dir2D.y, dir2D.x)) * halfWidth;
                    glm::vec3 perpOffset(perp.x, 0.0f, perp.y);

                    events::debugdraw::DrawLineCommand centerLine;
                    centerLine.start = rampStartPos;
                    centerLine.end = worldPosition;
                    centerLine.color = glm::vec4(0.2f, 0.6f, 1.0f, 1.0f);
                    dispatcher.execute(centerLine);

                    events::debugdraw::DrawLineCommand leftLine;
                    leftLine.start = rampStartPos + perpOffset;
                    leftLine.end = worldPosition + perpOffset;
                    leftLine.color = glm::vec4(0.2f, 0.6f, 1.0f, 0.5f);
                    dispatcher.execute(leftLine);

                    events::debugdraw::DrawLineCommand rightLine;
                    rightLine.start = rampStartPos - perpOffset;
                    rightLine.end = worldPosition - perpOffset;
                    rightLine.color = glm::vec4(0.2f, 0.6f, 1.0f, 0.5f);
                    dispatcher.execute(rightLine);
                }
            }
            return;
        }

        // VK-1615: open the sculpt stroke here rather than at the top of the function, so
        // Ramp (which returned above with its own atomic stroke) and Stamp's
        // !isFirstApplication early-out never open one.
        beginStroke(targetEntity->id, StrokeTool::Sculpt, isFirstApplication);

        // VK-1653: everything past the mode state is the mode-free core the MCP strokes share.
        // An absent or invalid stamp dispatches a 0x0 stamp size, exactly what BrushGPUParams'
        // defaults always sent when the old guarded assignment was skipped.
        const glm::uvec2 stampSize = (stampData && stampData->isValid())
            ? glm::uvec2(stampData->width, stampData->height)
            : glm::uvec2(0u);
        applySculptDab(*targetEntity, grid, brushType, brushParams, worldPosition, deltaTime, invert,
                       flattenTargetHeight, stampSize, ColliderTiming::PerDab);
    }

    TerrainService::DabOutcome TerrainService::applySculptDab(
        EntityHandle targetEntity, terrain::TerrainGrid* grid, terrain::BrushType brushType,
        const terrain::BrushParams& brushParams, const glm::vec3& worldPosition, float deltaTime,
        bool invert, float flattenTarget, glm::uvec2 stampSize, ColliderTiming colliders)
    {
        DabOutcome outcome;
        std::vector<terrain::TileCoord>& modifiedTiles = outcome.modifiedTiles;

        auto& dispatcher = events::EventDispatcher::instance();

        glm::vec2 brushCenter(worldPosition.x, worldPosition.z);
        float worldTileSize = 32.0f;
        const auto& allTiles = grid->getAllTiles();
        if (!allTiles.empty())
        {
            worldTileSize = allTiles[0]->config.worldTileSize;
        }
        auto affectedTiles = terrain::BrushSampler::getAffectedTiles(
            brushCenter, brushParams.radius, worldTileSize);
        outcome.footprintTiles = static_cast<uint32_t>(affectedTiles.size());

        auto cacheIt = fileCaches.find(targetEntity.id);
        auto fileCache = (cacheIt != fileCaches.end()) ? cacheIt->second : nullptr;

        // VK-1616: hydraulic erosion is not a per-tile dispatch -- water has to cross tile seams --
        // so it owns the rest of the flow itself (gather, simulate, scatter, sync, notify). The
        // caller has already opened the sculpt stroke, so it inherits the stroke's undo capture
        // unchanged. It always defers its colliders, whatever `colliders` says.
        if (brushType == terrain::BrushType::Hydraulic)
        {
            applyHydraulicErosion(targetEntity, grid, fileCache, worldPosition, brushParams,
                                  deltaTime, invert);
            return outcome;
        }

        for (const auto& coord : affectedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
            {
                if (fileCache && fileCache->hasCoord(coord))
                {
                    streamInTile(targetEntity, coord.x, coord.z);
                    tile = grid->getTile(coord);
                }
                if (!tile)
                {
                    ++outcome.missingTiles;
                    continue;
                }
            }

            if (!brushComputeProvider)
            {
                ++outcome.failedTiles;
                continue;
            }

            if (fileCache && !tile->hasHeightData())
            {
                if (!fileCache->ensureHeightsLoaded(*tile))
                {
                    ++outcome.unloadedTiles;
                    continue;
                }
            }
            if (fileCache)
                fileCache->markDirty(coord);

            terrain::BrushGPUParams gpuParams;
            gpuParams.brushCenter = brushCenter;
            gpuParams.tileWorldOrigin = glm::vec2(
                static_cast<float>(tile->coord.x) * tile->config.worldTileSize,
                static_cast<float>(tile->coord.z) * tile->config.worldTileSize);
            gpuParams.brushRadius = brushParams.radius;
            gpuParams.brushStrength = brushParams.strength;
            gpuParams.vertexSpacing = tile->config.getVertexSpacing();
            gpuParams.verticesPerSide = tile->config.getVertexCount();
            gpuParams.falloff = brushParams.falloff;
            gpuParams.shape = brushParams.shape;
            gpuParams.brushType = brushType;
            gpuParams.deltaTime = deltaTime;
            gpuParams.targetHeight = flattenTarget;
            gpuParams.minHeight = tile->config.minHeight;
            gpuParams.maxHeight = tile->config.maxHeight;
            gpuParams.invert = (brushType == terrain::BrushType::Stamp)
                ? (invert != brushParams.stampSubtract)  // XOR: Shift toggles the UI mode
                : invert;
            gpuParams.stampRotation = brushParams.stampRotation;
            gpuParams.stampScale = brushParams.stampScale;
            gpuParams.talusAngle = brushParams.talusAngle;
            gpuParams.terraceStepHeight = brushParams.terraceStepHeight;
            gpuParams.terraceSharpness = brushParams.terraceSharpness;
            gpuParams.stampWidth = stampSize.x;
            gpuParams.stampHeight = stampSize.y;

            // VK-1615: snapshot the CPU height mirror BEFORE the first dispatch that
            // touches this tile. applyBrushGPU takes the plane by non-const reference --
            // it uploads it, dispatches, blocks on a fence and memcpys the result back --
            // so the CPU array is authoritative here and fully resolved on return.
            captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                       ::events::terrain::StrokeDataKind::Heights));

            // VK-1645: on a covered tile the brush edits the authoritative BASE, not the
            // composite. applyBrushGPU takes a bare std::vector<float>& and sizes its dispatch
            // from gpuParams.verticesPerSide, so re-pointing it is a pure substitution.
            std::vector<float>& authoritative = authoritativeHeights(grid->getHeightLayers(), *tile);
            const bool editingBase = (&authoritative != &tile->heightData);

            if (brushComputeProvider->applyBrushGPU(authoritative, gpuParams))
            {
                if (editingBase)
                    grid->getHeightLayers().markBaseDirty(coord);

                tile->isDirty = true;
                tile->setAllLODsDirty();
                modifiedTiles.push_back(coord);
            }
            else
            {
                ++outcome.failedTiles;
                vfLogError("GPU brush application failed for tile ({}, {})", coord.x, coord.z);
            }
        }

        // VK-1645: fold base edits back into derived output FIRST. The seam sync below, the
        // collider rebuild at the end, and the stroke's "after" capture at finalize all read
        // tile->heightData, so a deferred recompose would hand every one of them stale geometry.
        recomposeAfterAuthoritativeEdit(grid, modifiedTiles);

        // VK-1745: with the +X / +Z neighbours the seam sync writes.
        const std::vector<terrain::TileCoord> weldedTiles =
            terrain::seamColliderTiles(modifiedTiles, terrain::SeamWeld::Heights);
        markTilesEdited(targetEntity.id, weldedTiles);

        // Synchronize boundary heights between adjacent modified tiles
        syncBrushBoundaryHeights(grid, modifiedTiles);

        events::brush::BrushAppliedNotification notification;
        notification.position = worldPosition;
        notification.type = brushType;
        dispatcher.publish(notification);

        // VK-1653: the editor brush keeps its immediate per-dab rebuild. An authoring stroke runs
        // every dab inside one call, so it settles each tile's collider once, when the stroke
        // finalizes, exactly like the hydraulic brush does across a held drag.
        if (colliders == ColliderTiming::PerDab)
            rebuildModifiedColliders(targetEntity, grid, weldedTiles);
        else
            deferStrokeColliders(targetEntity, weldedTiles);

        return outcome;
    }

    void TerrainService::applyPaintBrush(const glm::vec3& worldPosition, float deltaTime, bool invert, bool isFirstApplication)
    {
        if (saveInProgress.load(std::memory_order_acquire))
            return;

        auto& dispatcher = events::EventDispatcher::instance();

        auto targetEntity = dispatcher.query(events::paint::GetPaintTargetEntityQuery{});
        if (!targetEntity.has_value())
            return;

        auto gridIt = terrainGrids.find(targetEntity->id);
        if (gridIt == terrainGrids.end())
            return;

        terrain::TerrainGrid* grid = gridIt->second.get();

        auto brushParams = dispatcher.query(events::paintBrush::GetPaintBrushParamsQuery{});
        auto brushType = dispatcher.query(events::paintBrush::GetPaintBrushTypeQuery{});

        // VK-1614: a wetness/snow stroke writes one world-anchored image, not the per-tile weight
        // maps, so it short-circuits the whole tile loop below (no affected-tile query, no
        // stream-in, no palette indirection, no cross-channel renormalisation).
        if (brushParams.target != terrain::PaintTarget::Layers)
        {
            if (surfaceMask && surfaceMask->isValid())
            {
                terrain::SurfaceMaskBrushApplicator::ApplyParams maskParams;
                maskParams.brushCenter = glm::vec2(worldPosition.x, worldPosition.z);
                maskParams.maskWorldRect = surfaceMaskWorldRect;
                maskParams.brushRadius = brushParams.radius;
                maskParams.brushStrength = brushParams.strength;
                maskParams.brushOpacity = brushParams.opacity;
                maskParams.falloff = brushParams.falloff;
                maskParams.shape = brushParams.shape;
                maskParams.channel = terrain::paintTargetToMaskChannel(brushParams.target);
                maskParams.deltaTime = deltaTime;
                maskParams.invert = invert;

                // VK-1615: snapshot the painted channel's plane once per stroke, before the
                // first dab. The mask is one world-anchored image, so the undo entry is
                // bounded by the union of the per-dab dirty rects instead of per-tile.
                beginSurfaceMaskStroke(targetEntity->id, maskParams.channel, isFirstApplication);

                const auto dirtyRect =
                    terrain::SurfaceMaskBrushApplicator::apply(*surfaceMask, maskParams);
                accumulateStrokeMaskDirty(dirtyRect);
                if (!dirtyRect.isEmpty())
                {
                    // Whole-image re-upload: the mask is one texture, and a partial vk::BufferImageCopy
                    // would need its own staging slice per stroke for a 4 MB image that is only
                    // touched while a human is dragging a brush. Revisit if profiling says otherwise.
                    surfaceMaskPixelsDirty.store(true, std::memory_order_release);
                }
            }

            events::paintBrush::PaintBrushAppliedNotification maskNotification;
            maskNotification.position = worldPosition;
            maskNotification.type = brushType;
            dispatcher.publish(maskNotification);
            return;
        }

        // VK-1615: only the Layers target reaches here; the wetness/snow branch above
        // opened its own surface-mask stroke and returned.
        beginStroke(targetEntity->id, StrokeTool::Paint, isFirstApplication);

        // VK-1653: the weight-map half is the mode-free core the MCP paint strokes share. The
        // editor keeps today's behaviour: a 9th layer evicts the least-used channel of the tile.
        applyLayerPaintDab(*targetEntity, grid, brushType, brushParams, worldPosition, deltaTime,
                           invert, ChannelEviction::Allow);
    }

    TerrainService::DabOutcome TerrainService::applyLayerPaintDab(
        EntityHandle targetEntity, terrain::TerrainGrid* grid, terrain::PaintBrushType brushType,
        const terrain::PaintBrushParams& brushParams, const glm::vec3& worldPosition, float deltaTime,
        bool invert, ChannelEviction eviction)
    {
        // VK-1653: modifiedTiles here lists every tile the brush was APPLIED to, whether or not
        // the falloff reached one of its texels -- the paint counterpart of the sculpt core, where
        // a dispatch rewrites the whole plane. What actually changed is decided by the stroke's
        // undo entry, which prunes unchanged tiles.
        DabOutcome outcome;

        auto& dispatcher = events::EventDispatcher::instance();

        float worldTileSize = 32.0f;
        const auto& allTiles = grid->getAllTiles();
        if (!allTiles.empty())
        {
            worldTileSize = allTiles[0]->config.worldTileSize;
        }

        glm::vec2 brushCenter(worldPosition.x, worldPosition.z);
        auto affectedTiles = terrain::BrushSampler::getAffectedTiles(
            brushCenter, brushParams.radius, worldTileSize);
        outcome.footprintTiles = static_cast<uint32_t>(affectedTiles.size());

        auto cacheIt = fileCaches.find(targetEntity.id);
        auto paintFileCache = (cacheIt != fileCaches.end()) ? cacheIt->second : nullptr;

        for (const auto& coord : affectedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
            {
                if (paintFileCache && paintFileCache->hasCoord(coord))
                {
                    streamInTile(targetEntity, coord.x, coord.z);
                    tile = grid->getTile(coord);
                }
                if (!tile)
                {
                    ++outcome.missingTiles;
                    continue;
                }
            }

            if (paintFileCache && !tile->hasHeightData())
                paintFileCache->ensureHeightsLoaded(*tile);

            // Without its heights, it would get the weights of the file back when they are read later.
            if (!tile->hasHeightData() || !tile->hasWeightMap())
            {
                ++outcome.unloadedTiles;
                continue;
            }
            if (paintFileCache)
                paintFileCache->markDirty(coord);

            if (brushParams.activeLayer >= terrain::MAX_TERRAIN_LAYERS)
                continue;

            if (brushType == terrain::PaintBrushType::SetBaseLayer)
            {
                uint8_t newBase = static_cast<uint8_t>(brushParams.activeLayer);
                if (tile->weightMap.layerIndices[0] != newBase)
                {
                    // VK-1615: initializeDefault wipes every channel of the whole tile, so
                    // the snapshot has to precede it.
                    captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                               ::events::terrain::StrokeDataKind::Weights));

                    tile->weightMap.initializeDefault(tile->weightMap.resolution);
                    tile->weightMap.layerIndices[0] = newBase;
                    tile->weightMapDirty = true;
                    tile->weightMapGPUDirty = true;
                }
                outcome.modifiedTiles.push_back(coord);
                continue;
            }

            // VK-1653: WeightBrushApplicator::apply calls assignChannel BEFORE it looks at the
            // brush type, and assignChannel evicts the least-used channel -- zeroing it and
            // renormalising the WHOLE tile -- when the layer has no channel and none is free.
            // Refuse decides here, ahead of the Weights capture, so a refused tile is neither
            // mutated nor snapshotted.
            if (eviction == ChannelEviction::Refuse)
            {
                const auto paletteLayer = static_cast<uint8_t>(brushParams.activeLayer);

                // apply() swaps Paint and Erase under invert; mirror it so the right test runs.
                terrain::PaintBrushType effectiveType = brushType;
                if (invert && brushType == terrain::PaintBrushType::PaintLayer)
                    effectiveType = terrain::PaintBrushType::EraseLayer;
                else if (invert && brushType == terrain::PaintBrushType::EraseLayer)
                    effectiveType = terrain::PaintBrushType::PaintLayer;

                if (effectiveType == terrain::PaintBrushType::EraseLayer
                    && tile->weightMap.findChannel(paletteLayer) == 0xFF)
                {
                    // Nothing to erase on this tile: that completes the dab here, it is not a skip.
                    outcome.modifiedTiles.push_back(coord);
                    continue;
                }

                if ((effectiveType == terrain::PaintBrushType::PaintLayer
                     || effectiveType == terrain::PaintBrushType::FillLayer)
                    && !canPaintWithoutEviction(tile->weightMap, paletteLayer))
                {
                    ++outcome.refusedTiles;
                    continue;
                }
            }

            terrain::WeightBrushApplicator::ApplyParams applyParams;
            applyParams.brushCenter = brushCenter;
            applyParams.tileWorldOrigin = glm::vec2(
                static_cast<float>(tile->coord.x) * tile->config.worldTileSize,
                static_cast<float>(tile->coord.z) * tile->config.worldTileSize);
            applyParams.brushRadius = brushParams.radius;
            applyParams.brushStrength = brushParams.strength;
            applyParams.brushOpacity = brushParams.opacity;
            applyParams.vertexSpacing = tile->config.getVertexSpacing();
            applyParams.verticesPerSide = tile->config.getVertexCount();
            applyParams.falloff = brushParams.falloff;
            applyParams.shape = brushParams.shape;
            applyParams.brushType = brushType;
            applyParams.activeLayer = brushParams.activeLayer;
            applyParams.deltaTime = deltaTime;
            applyParams.invert = invert;

            // VK-1615: apply() may evict a channel via assignChannel, which zeroes that
            // channel and renormalises every texel of the tile -- a mutation well outside
            // the brush footprint -- so the whole weight map (including the layerIndices
            // palette) is snapshotted before the call.
            captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                       ::events::terrain::StrokeDataKind::Weights));

            if (terrain::WeightBrushApplicator::apply(tile->weightMap, applyParams))
            {
                tile->weightMapDirty = true;
                tile->weightMapGPUDirty = true;
            }
            outcome.modifiedTiles.push_back(coord);
        }

        events::paintBrush::PaintBrushAppliedNotification paintNotification;
        paintNotification.position = worldPosition;
        paintNotification.type = brushType;
        dispatcher.publish(paintNotification);

        markUnsaved(targetEntity.id);

        return outcome;
    }

    void TerrainService::applyHoleBrush(const glm::vec3& worldPosition, bool erase, bool isFirstApplication)
    {
        if (saveInProgress.load(std::memory_order_acquire))
            return;

        auto& dispatcher = events::EventDispatcher::instance();

        auto targetEntity = dispatcher.query(events::hole::GetHoleTargetEntityQuery{});
        if (!targetEntity.has_value())
            return;

        auto gridIt = terrainGrids.find(targetEntity->id);
        if (gridIt == terrainGrids.end())
            return;

        terrain::TerrainGrid* grid = gridIt->second.get();

        auto brushParams = dispatcher.query(events::holeBrush::GetHoleBrushParamsQuery{});

        beginStroke(targetEntity->id, StrokeTool::Hole, isFirstApplication);

        float worldTileSize = 32.0f;
        const auto& allTiles = grid->getAllTiles();
        if (!allTiles.empty())
        {
            worldTileSize = allTiles[0]->config.worldTileSize;
        }

        glm::vec2 brushCenter(worldPosition.x, worldPosition.z);
        auto affectedTiles = terrain::BrushSampler::getAffectedTiles(
            brushCenter, brushParams.radius, worldTileSize);

        auto cacheIt = fileCaches.find(targetEntity->id);
        auto fileCache = (cacheIt != fileCaches.end()) ? cacheIt->second : nullptr;

        std::vector<terrain::TileCoord> modifiedTiles;
        for (const auto& coord : affectedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
            {
                if (fileCache && fileCache->hasCoord(coord))
                {
                    streamInTile(*targetEntity, coord.x, coord.z);
                    tile = grid->getTile(coord);
                }
                if (!tile)
                    continue;
            }

            if (fileCache && !tile->hasHeightData())
            {
                if (!fileCache->ensureHeightsLoaded(*tile))
                    continue;
            }

            // VK-1615: must precede initializeHoleMask() so a tile that had NO hole mask
            // before the stroke is captured as empty, and undo restores it to having none.
            captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                       ::events::terrain::StrokeDataKind::Holes));

            if (!tile->hasHoleMask())
                tile->initializeHoleMask();

            if (fileCache)
                fileCache->markDirty(coord);

            terrain::HoleBrushApplicator::ApplyParams applyParams;
            applyParams.brushCenter = brushCenter;
            applyParams.tileWorldOrigin = glm::vec2(
                static_cast<float>(tile->coord.x) * tile->config.worldTileSize,
                static_cast<float>(tile->coord.z) * tile->config.worldTileSize);
            applyParams.brushRadius = brushParams.radius;
            applyParams.vertexSpacing = tile->config.getVertexSpacing();
            applyParams.quadsPerSide = tile->config.getVertexCount() - 1;
            applyParams.falloff = brushParams.falloff;
            applyParams.shape = brushParams.shape;
            applyParams.erase = erase;

            if (terrain::HoleBrushApplicator::apply(tile->holeMask, applyParams))
            {
                tile->topologyDirty = true;
                tile->isDirty = true;
                tile->setAllLODsDirty();
                modifiedTiles.push_back(coord);
            }
        }

        if (!modifiedTiles.empty())
        {
            // VK-1745: with the four neighbours the hole seam sync writes.
            const std::vector<terrain::TileCoord> weldedTiles =
                terrain::seamColliderTiles(modifiedTiles, terrain::SeamWeld::Holes);
            markTilesEdited(targetEntity->id, weldedTiles);
            syncHoleBoundaries(grid, modifiedTiles);
            rebuildModifiedColliders(*targetEntity, grid, weldedTiles);

            events::holeBrush::HoleBrushAppliedNotification notification;
            notification.position = worldPosition;
            dispatcher.publish(notification);

            markUnsaved(targetEntity->id);
        }
    }

    void TerrainService::markTilesEdited(uint64_t terrainEntityId, const std::vector<terrain::TileCoord>& coords)
    {
        const auto gridIt = terrainGrids.find(terrainEntityId);
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (gridIt == terrainGrids.end() || cacheIt == fileCaches.end() || !cacheIt->second)
            return; // without a file every save writes all tiles

        for (const terrain::TileCoord& coord : coords)
        {
            terrain::TerrainTile* tile = gridIt->second->getTile(coord);
            if (tile && cacheIt->second->ensureHeightsLoaded(*tile))
                cacheIt->second->markDirty(coord);
        }
    }

    void TerrainService::syncHoleBoundaries(terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& modifiedTiles)
    {
        uint32_t vertexCount = 0;
        const auto& allTiles = grid->getAllTiles();
        if (!allTiles.empty())
            vertexCount = allTiles[0]->config.getVertexCount();
        if (vertexCount < 2)
            return;

        uint32_t quadCount = vertexCount - 1;
        uint32_t lastQuad = quadCount - 1;

        constexpr uint8_t holeKind =
            ::events::terrain::strokeKindBit(::events::terrain::StrokeDataKind::Holes);

        for (const auto& coord : modifiedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile || !tile->hasHoleMask())
                continue;

            // VK-1615: this helper writes FOUR neighbour tiles, none of which are in the
            // caller's modifiedTiles list. Capturing here is what makes a hole stroke's
            // undo cover the whole seam; captureStrokeTileBefore is a no-op when no stroke
            // is open, so the non-brush callers are unaffected.
            captureStrokeTileBefore(grid, *tile, holeKind);

            // Sync +X neighbor: tile's last quad column == neighbor's first quad column
            terrain::TerrainTile* neighborPX = grid->getTile({coord.x + 1, coord.z});
            if (neighborPX)
            {
                captureStrokeTileBefore(grid, *neighborPX, holeKind);

                if (!neighborPX->hasHoleMask())
                    neighborPX->initializeHoleMask();

                bool changed = false;
                for (uint32_t z = 0; z < quadCount; ++z)
                {
                    bool holeVal = tile->isHole(lastQuad, z);
                    if (neighborPX->isHole(0, z) != holeVal)
                    {
                        neighborPX->setHole(0, z, holeVal);
                        changed = true;
                    }
                }
                if (changed)
                {
                    neighborPX->topologyDirty = true;
                    neighborPX->isDirty = true;
                    neighborPX->setAllLODsDirty();
                }
            }

            // Sync -X neighbor: tile's first quad column == neighbor's last quad column
            terrain::TerrainTile* neighborNX = grid->getTile({coord.x - 1, coord.z});
            if (neighborNX)
            {
                captureStrokeTileBefore(grid, *neighborNX, holeKind);

                if (!neighborNX->hasHoleMask())
                    neighborNX->initializeHoleMask();

                bool changed = false;
                for (uint32_t z = 0; z < quadCount; ++z)
                {
                    bool holeVal = tile->isHole(0, z);
                    if (neighborNX->isHole(lastQuad, z) != holeVal)
                    {
                        neighborNX->setHole(lastQuad, z, holeVal);
                        changed = true;
                    }
                }
                if (changed)
                {
                    neighborNX->topologyDirty = true;
                    neighborNX->isDirty = true;
                    neighborNX->setAllLODsDirty();
                }
            }

            // Sync +Z neighbor: tile's last quad row == neighbor's first quad row
            terrain::TerrainTile* neighborPZ = grid->getTile({coord.x, coord.z + 1});
            if (neighborPZ)
            {
                captureStrokeTileBefore(grid, *neighborPZ, holeKind);

                if (!neighborPZ->hasHoleMask())
                    neighborPZ->initializeHoleMask();

                bool changed = false;
                for (uint32_t x = 0; x < quadCount; ++x)
                {
                    bool holeVal = tile->isHole(x, lastQuad);
                    if (neighborPZ->isHole(x, 0) != holeVal)
                    {
                        neighborPZ->setHole(x, 0, holeVal);
                        changed = true;
                    }
                }
                if (changed)
                {
                    neighborPZ->topologyDirty = true;
                    neighborPZ->isDirty = true;
                    neighborPZ->setAllLODsDirty();
                }
            }

            // Sync -Z neighbor: tile's first quad row == neighbor's last quad row
            terrain::TerrainTile* neighborNZ = grid->getTile({coord.x, coord.z - 1});
            if (neighborNZ)
            {
                captureStrokeTileBefore(grid, *neighborNZ, holeKind);

                if (!neighborNZ->hasHoleMask())
                    neighborNZ->initializeHoleMask();

                bool changed = false;
                for (uint32_t x = 0; x < quadCount; ++x)
                {
                    bool holeVal = tile->isHole(x, 0);
                    if (neighborNZ->isHole(x, lastQuad) != holeVal)
                    {
                        neighborNZ->setHole(x, lastQuad, holeVal);
                        changed = true;
                    }
                }
                if (changed)
                {
                    neighborNZ->topologyDirty = true;
                    neighborNZ->isDirty = true;
                    neighborNZ->setAllLODsDirty();
                }
            }
        }
    }

    void TerrainService::applyRamp(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                    const glm::vec3& startPos, const glm::vec3& endPos,
                                    const terrain::BrushParams& params)
    {
        glm::vec2 start2D(startPos.x, startPos.z);
        glm::vec2 end2D(endPos.x, endPos.z);
        glm::vec2 segDir = end2D - start2D;
        float segLength = glm::length(segDir);
        if (segLength < 0.01f)
            return;

        float halfWidth = params.rampWidth * 0.5f;
        float totalHalfWidth = halfWidth + params.rampFalloff;

        // Get affected tiles using AABB of segment + width
        auto affectedTiles = terrain::BrushSampler::getAffectedTilesForSegment(
            start2D, end2D, totalHalfWidth,
            grid->getAllTiles().empty() ? 32.0f : grid->getAllTiles()[0]->config.worldTileSize);

        auto cacheIt = fileCaches.find(targetEntity.id);
        auto fileCache = (cacheIt != fileCaches.end()) ? cacheIt->second : nullptr;

        std::vector<terrain::TileCoord> modifiedTiles;

        for (const auto& coord : affectedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
                continue;

            if (fileCache && !tile->hasHeightData())
            {
                if (!fileCache->ensureHeightsLoaded(*tile))
                    continue;
            }
            if (fileCache)
                fileCache->markDirty(coord);

            // VK-1615: ramp is the one CPU-side sculpt brush -- it writes the height plane
            // directly in the loop below.
            captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                       ::events::terrain::StrokeDataKind::Heights));

            uint32_t vertCount = tile->config.getVertexCount();
            float vertSpacing = tile->config.getVertexSpacing();
            glm::vec2 tileOrigin(
                static_cast<float>(tile->coord.x) * tile->config.worldTileSize,
                static_cast<float>(tile->coord.z) * tile->config.worldTileSize);

            // VK-1645: same routing as the GPU sculpt brush -- the base on a covered tile, the
            // tile's own plane otherwise.
            std::vector<float>& heights = authoritativeHeights(grid->getHeightLayers(), *tile);
            const bool editingBase = (&heights != &tile->heightData);

            bool tileModified = false;

            for (uint32_t z = 0; z < vertCount; ++z)
            {
                for (uint32_t x = 0; x < vertCount; ++x)
                {
                    glm::vec2 vertPos = tileOrigin + glm::vec2(static_cast<float>(x), static_cast<float>(z)) * vertSpacing;

                    terrain::SegmentProjection projection =
                        terrain::projectOntoSegment(vertPos, start2D, end2D, segLength);

                    if (projection.distance > totalHalfWidth)
                        continue;

                    // Target height: linear interpolation along ramp
                    float targetHeight = glm::mix(startPos.y, endPos.y, projection.t);

                    // Blend factor based on perpendicular distance
                    float blend = terrain::corridorBlend(
                        projection.distance, halfWidth, params.rampFalloff);

                    uint32_t idx = z * vertCount + x;
                    float currentHeight = heights[idx];
                    heights[idx] = glm::mix(currentHeight, targetHeight, blend);
                    tileModified = true;
                }
            }

            if (tileModified)
            {
                if (editingBase)
                    grid->getHeightLayers().markBaseDirty(coord);

                tile->isDirty = true;
                tile->setAllLODsDirty();
                modifiedTiles.push_back(coord);
            }
        }

        // VK-1645: derived output first -- the seam sync and the collider rebuild below both
        // read tile->heightData.
        recomposeAfterAuthoritativeEdit(grid, modifiedTiles);

        // VK-1745: with the +X / +Z neighbours the seam sync writes.
        const std::vector<terrain::TileCoord> weldedTiles =
            terrain::seamColliderTiles(modifiedTiles, terrain::SeamWeld::Heights);
        markTilesEdited(targetEntity.id, weldedTiles);
        syncBrushBoundaryHeights(grid, modifiedTiles);

        events::brush::BrushAppliedNotification notification;
        notification.position = endPos;
        notification.type = terrain::BrushType::Ramp;
        events::EventDispatcher::instance().publish(notification);

        rebuildModifiedColliders(targetEntity, grid, weldedTiles);
    }

    void TerrainService::syncBrushBoundaryHeights(terrain::TerrainGrid* grid, const std::vector<terrain::TileCoord>& modifiedTiles)
    {
        if (modifiedTiles.empty())
            return;

        constexpr uint8_t heightKind =
            ::events::terrain::strokeKindBit(::events::terrain::StrokeDataKind::Heights);

        const terrain::TerrainHeightLayerStore& store = grid->getHeightLayers();

        for (const auto& coord : modifiedTiles)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile || !tile->hasHeightData())
                continue;

            uint32_t vertCount = tile->config.getVertexCount();
            uint32_t lastIdx = vertCount - 1;

            // VK-1645: this helper owns UNCOVERED <-> UNCOVERED seams only. Where either side is
            // covered by a reserved height layer, the seam is derived output and belongs to
            // TerrainGrid::normalizeDerivedSeams, which knows which side is authoritative.
            // Averaging here would write an uncovered neighbour's authoritative plane from a
            // covered tile's derived value -- and because the covered tile is rebuilt from its
            // base on every recompose while the neighbour is not, that drags the neighbour's edge
            // halfway toward it on every single cycle.
            const bool tileCovered = store.isCovered(coord);

            // VK-1615: the averaging below writes BOTH sides of each seam, so the +X/+Z
            // neighbours are mutated even though they are not in modifiedTiles. Capturing
            // them here is what stops an undo from leaving a visible seam.
            //
            // The strokeActive guard inside captureStrokeTileBefore is load-bearing: this
            // helper is also called by the spline-terrain handlers, which must not
            // accumulate into a brush stroke's snapshot.
            captureStrokeTileBefore(grid, *tile, heightKind);

            // Sync +X boundary: tile's last column == neighbor's first column
            terrain::TerrainTile* neighborPX = grid->getTile({coord.x + 1, coord.z});
            if (neighborPX && neighborPX->hasHeightData()
                && !tileCovered && !store.isCovered(neighborPX->coord))
            {
                captureStrokeTileBefore(grid, *neighborPX, heightKind);

                for (uint32_t z = 0; z < vertCount; ++z)
                {
                    float avg = (tile->heightData[z * vertCount + lastIdx] +
                                 neighborPX->heightData[z * vertCount]) * 0.5f;
                    tile->heightData[z * vertCount + lastIdx] = avg;
                    neighborPX->heightData[z * vertCount] = avg;
                }
                neighborPX->isDirty = true;
                neighborPX->setAllLODsDirty();
            }

            // Sync +Z boundary: tile's last row == neighbor's first row
            terrain::TerrainTile* neighborPZ = grid->getTile({coord.x, coord.z + 1});
            if (neighborPZ && neighborPZ->hasHeightData()
                && !tileCovered && !store.isCovered(neighborPZ->coord))
            {
                captureStrokeTileBefore(grid, *neighborPZ, heightKind);

                for (uint32_t x = 0; x < vertCount; ++x)
                {
                    float avg = (tile->heightData[lastIdx * vertCount + x] +
                                 neighborPZ->heightData[x]) * 0.5f;
                    tile->heightData[lastIdx * vertCount + x] = avg;
                    neighborPZ->heightData[x] = avg;
                }
                neighborPZ->isDirty = true;
                neighborPZ->setAllLODsDirty();
            }
        }
    }

    // VK-1616 hydraulic erosion.
    //
    // Every other sculpt brush dispatches once per tile over that tile's own heightmap. That cannot
    // work here: the pipe model moves water between neighbouring cells, so a per-tile dispatch would
    // wall the flow off at every seam and pile a deposition ridge along it. Instead this gathers one
    // rect in GLOBAL VERTEX space -- tiles duplicate their shared edge row/column, so tile-local
    // (lx, lz) of tile (tx, tz) is simply global (tx*quads + lx, tz*quads + lz) -- simulates it in a
    // single dispatch chain, and scatters back. Because the scatter loop is per tile, a seam vertex
    // is written once per owning tile with the same value, so seams stay exact by construction and
    // the syncBrushBoundaryHeights averaging below is a bit-identity no-op ((a + a) * 0.5 == a
    // exactly in IEEE-754). It also covers the diagonal corner owner, which that helper has never
    // handled.
    void TerrainService::applyHydraulicErosion(EntityHandle targetEntity, terrain::TerrainGrid* grid,
                                               std::shared_ptr<terrain::TerrainFileCache> fileCache,
                                               const glm::vec3& worldPosition,
                                               const terrain::BrushParams& brushParams,
                                               float deltaTime, bool invert)
    {
        if (!grid || !brushComputeProvider)
            return;

        const glm::vec2 brushCenter(worldPosition.x, worldPosition.z);

        const terrain::TerrainTileConfig& config = grid->getTileConfig();
        const float spacing = config.getVertexSpacing();
        const uint32_t vertexCount = config.getVertexCount();
        const uint32_t quads = config.getQuadCount();
        if (spacing <= 0.0f || quads == 0 || vertexCount == 0)
            return;

        const terrain::HydraulicRegion region =
            terrain::computeHydraulicRegion(brushCenter, brushParams.radius, spacing);
        if (!region.valid())
            return;

        // Derived from the region, not from BrushSampler: the two disagree by up to one vertex at
        // the edges, and missing an owner would write one side of a seam and not the other.
        const terrain::HydraulicTileSpan span = terrain::hydraulicTileSpan(region, quads);

        std::vector<terrain::TileCoord> touched;
        std::vector<terrain::TerrainTile*> tiles;
        for (int32_t tz = span.minZ; tz <= span.maxZ; ++tz)
        {
            for (int32_t tx = span.minX; tx <= span.maxX; ++tx)
            {
                const terrain::TileCoord coord(tx, tz);
                terrain::TerrainTile* tile = grid->getTile(coord);
                if (!tile)
                {
                    if (fileCache && fileCache->hasCoord(coord))
                    {
                        streamInTile(targetEntity, coord.x, coord.z);
                        tile = grid->getTile(coord);
                    }
                    if (!tile)
                        continue;
                }

                if (fileCache && !tile->hasHeightData())
                    fileCache->ensureHeightsLoaded(*tile);
                if (!tile->hasHeightData())
                    continue;

                // The whole global-vertex mapping assumes one resolution and one tile size across
                // the grid. TerrainGrid constructs every tile from its single config, so this only
                // fires if that ever stops being true - in which case bailing beats writing a
                // scrambled field.
                if (tile->config.getVertexCount() != vertexCount ||
                    tile->config.worldTileSize != config.worldTileSize)
                {
                    vfLogError("Hydraulic erosion: tile ({}, {}) config differs from the grid config",
                               coord.x, coord.z);
                    return;
                }

                if (fileCache)
                    fileCache->markDirty(coord);

                // Undo capture, exactly as the per-tile path does it: per-kind first touch, guarded
                // by strokeActive, so this is a no-op on every dab after the first.
                captureStrokeTileBefore(grid, *tile, ::events::terrain::strokeKindBit(
                                            ::events::terrain::StrokeDataKind::Heights));

                touched.push_back(coord);
                tiles.push_back(tile);
            }
        }

        if (tiles.empty())
            return;

        // VK-1645: refused on a covered rect rather than made subtly wrong.
        //
        // The gather below rests on the invariant stated above -- every owner of a seam vertex
        // already holds the same value. Base-vs-derived ownership breaks exactly that: on a mixed
        // rect a covered tile's base and an uncovered tile's derived plane legitimately differ at
        // their shared vertex, so the scatter would either be last-owner-wins or would re-weld
        // base across a seam, which is the one thing the layer model forbids. Getting it right
        // means a delta formulation plus a deterministic gather-owner rule -- a real design
        // problem in a multi-tile solver, filed as a follow-up rather than guessed at here.
        if (anyTileCovered(grid, touched))
        {
            if (!hydraulicCoveredWarned)
            {
                hydraulicCoveredWarned = true;
                vfLogWarning("Hydraulic erosion skipped: the brush covers tiles under a reserved "
                             "height layer (spline). Delete or hide the layer to erode there.");
            }
            return;
        }

        // Gather. Seam vertices are written more than once, but every owner already holds the same
        // value (that is the invariant syncBrushBoundaryHeights maintains), so the order is moot.
        std::vector<float> field(region.cellCount(), 0.0f);
        std::vector<uint32_t> validMask(region.cellCount(), 0u);

        auto forEachRegionVertex = [&](const terrain::TileCoord& coord, auto&& fn)
        {
            for (uint32_t lz = 0; lz <= quads; ++lz)
            {
                const int32_t gz = terrain::globalVertexForTileLocal(coord.z, lz, quads);
                if (gz < region.originZ || gz >= region.originZ + static_cast<int32_t>(region.height))
                    continue;
                for (uint32_t lx = 0; lx <= quads; ++lx)
                {
                    const int32_t gx = terrain::globalVertexForTileLocal(coord.x, lx, quads);
                    if (gx < region.originX || gx >= region.originX + static_cast<int32_t>(region.width))
                        continue;

                    const uint32_t cell = region.index(static_cast<uint32_t>(gx - region.originX),
                                                       static_cast<uint32_t>(gz - region.originZ));
                    fn(cell, lz * vertexCount + lx);
                }
            }
        };

        for (size_t i = 0; i < tiles.size(); ++i)
        {
            const terrain::TerrainTile* tile = tiles[i];
            forEachRegionVertex(touched[i], [&](uint32_t cell, uint32_t slot)
            {
                field[cell] = tile->heightData[slot];
                validMask[cell] = 1u;
            });
        }

        terrain::HydraulicParams params = terrain::makeHydraulicParams(brushParams, spacing);
        params.depositBias = invert;

        terrain::HydraulicBrushShape brush;
        brush.center = brushCenter;
        brush.radius = brushParams.radius;
        brush.falloff = brushParams.falloff;
        brush.shape = brushParams.shape;
        brush.vertexSpacing = spacing;

        const float strengthScale = terrain::hydraulicStrengthScale(brushParams.strength, deltaTime);
        const terrain::HydraulicGPUParams gpuParams = terrain::makeHydraulicGPUParams(
            region, params, brush, strengthScale, config.minHeight, config.maxHeight);

        if (!brushComputeProvider->applyHydraulicErosionGPU(field, validMask, gpuParams))
        {
            vfLogError("Hydraulic erosion dispatch failed for region {}x{}",
                       region.width, region.height);
            return;
        }

        // Scatter. Per tile rather than per vertex, which writes every owning slot for free.
        for (size_t i = 0; i < tiles.size(); ++i)
        {
            terrain::TerrainTile* tile = tiles[i];
            forEachRegionVertex(touched[i], [&](uint32_t cell, uint32_t slot)
            {
                if (validMask[cell] != 0u)
                    tile->heightData[slot] = field[cell];
            });
            tile->isDirty = true;
            tile->setAllLODsDirty();
        }

        // VK-1745: with the +X / +Z neighbours the seam sync writes.
        const std::vector<terrain::TileCoord> weldedTiles =
            terrain::seamColliderTiles(touched, terrain::SeamWeld::Heights);
        markTilesEdited(targetEntity.id, weldedTiles);
        syncBrushBoundaryHeights(grid, touched);

        events::brush::BrushAppliedNotification notification;
        notification.position = worldPosition;
        notification.type = terrain::BrushType::Hydraulic;
        events::EventDispatcher::instance().publish(notification);

        // Physics is owed a rebuild, but not this frame -- see strokeColliderPending in
        // TerrainService.hpp for why the hydraulic brush is the one that cannot afford it per dab.
        // The terrain counts as unsaved now all the same, because rebuildModifiedColliders is what
        // normally marks it and a mid-drag stroke must not look saved.
        markUnsaved(targetEntity.id);

        deferStrokeColliders(targetEntity, weldedTiles);
    }

    // VK-1653: extracted from applyHydraulicErosion so the authoring strokes (ColliderTiming::
    // AtStrokeEnd) queue the same way. Drained by flushPendingStrokeColliders below.
    void TerrainService::deferStrokeColliders(EntityHandle targetEntity,
                                              const std::vector<terrain::TileCoord>& tiles)
    {
        // A dab that modified nothing must not reset a queue another terrain still owes. The
        // hydraulic caller never passes an empty list, so this changes nothing for it.
        if (tiles.empty())
            return;

        if (strokeColliderEntityId != targetEntity.id)
        {
            strokeColliderPending.clear();
            strokeColliderEntityId = targetEntity.id;
        }
        for (const auto& coord : tiles)
        {
            if (std::find(strokeColliderPending.begin(), strokeColliderPending.end(), coord) ==
                strokeColliderPending.end())
                strokeColliderPending.push_back(coord);
        }
    }

    // Drained by finalizeTerrainStroke. Kept here next to the code that fills it.
    void TerrainService::flushPendingStrokeColliders()
    {
        if (strokeColliderPending.empty())
            return;

        std::vector<terrain::TileCoord> pending;
        pending.swap(strokeColliderPending);
        const uint64_t entityId = strokeColliderEntityId;
        strokeColliderEntityId = 0;

        auto gridIt = terrainGrids.find(entityId);
        if (gridIt == terrainGrids.end() || !gridIt->second)
            return;

        rebuildModifiedColliders(EntityHandle{entityId}, gridIt->second.get(), pending);
    }

    // Vegetation brush is now handled by VegetationBrushServiceImpl (instance-based placement)

}
