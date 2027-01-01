#include "TerrainService.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "terrain/TerrainGrid.hpp"
#include "terrain/TerrainTile.hpp"
#include "terrain/TerrainTypes.hpp"
#include "terrain/TerrainSurfaceMaskAsset.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../data/TerrainStrokeUndoCommands.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/terrain/TerrainStrokeEvents.hpp"
#include "../../events/editor/UndoRedoEvents.hpp"
#include <algorithm>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

// VK-1615 sculpt / weight-paint / hole / ramp / surface-mask stroke undo.
//
// Mirrors the cave brush (TerrainCaveBrushOps.cpp): the service latches a stroke, captures
// each tile's pre-stroke bytes the first time the stroke touches it, and drains the whole
// lot into one undo command when the stroke finalizes. Restore goes back through an event
// so the undo command never holds a pointer to this service or to the grid.

namespace services
{
    namespace
    {
        using Kind = ::events::terrain::StrokeDataKind;
    }

    const char* TerrainService::strokeLabelFor(StrokeTool tool)
    {
        switch (tool)
        {
        case StrokeTool::Sculpt:      return "Sculpt Terrain";
        case StrokeTool::Ramp:        return "Ramp Terrain";
        case StrokeTool::Paint:       return "Paint Terrain";
        case StrokeTool::Hole:        return "Terrain Holes";
        case StrokeTool::SurfaceMask: return "Paint Surface Mask";
        case StrokeTool::None:
        default:                      return "Edit Terrain";
        }
    }

    void TerrainService::beginStroke(uint64_t entityId, StrokeTool tool, bool isFirstApplication,
                                     std::string_view label)
    {
        // isFirst auto-flush, borrowed from the mesh brush: a stroke whose Finalize never
        // arrived (viewport collapsed mid-drag, tool or entity switched) is pushed here
        // rather than silently discarded. finalizeTerrainStroke() is a no-op when no
        // stroke is open.
        if (isFirstApplication || strokeEntityId != entityId || strokeTool != tool)
            finalizeTerrainStroke();

        if (!strokeActive)
        {
            strokeBefore.clear();
            strokeMaskBefore.clear();
            strokeMaskDirty = {};
            strokeMaskWidth = 0;
            strokeMaskHeight = 0;
            strokeMaskChannel = 0;
            strokeEntityId = entityId;
            strokeTool = tool;
            strokeActive = true;
            // VK-1653: only the call that OPENS a stroke names it, so a continuing dab can never
            // relabel the entry it is adding to.
            strokeLabel = label;
        }
    }

    void TerrainService::captureStrokeTileBefore(const terrain::TerrainGrid* grid,
                                                 const terrain::TerrainTile& tile, uint8_t kinds)
    {
        // The seam welds of a game edit come through here too, without a stroke.
        rememberBeforeGame(grid, tile, kinds);

        // No stroke open => no capture. This guard is what keeps the spline tool, which
        // shares syncBrushBoundaryHeights, from accumulating into a brush stroke's entry.
        if (!strokeActive)
            return;

        auto& entry = strokeBefore[tile.coord]; // default-constructs on first touch

        // VK-1645: a Heights request snapshots whichever plane is AUTHORITATIVE for this tile.
        // On a covered tile that is the base block, and the derived composite is worth nothing
        // in an undo entry -- writing it back would be erased by the next recompose. On an
        // uncovered tile the derived plane IS the authority, exactly as before.
        const terrain::BaseHeightBlock* baseBlock = nullptr;
        if (grid && grid->getHeightLayers().isCovered(tile.coord))
            baseBlock = grid->getHeightLayers().base(tile.coord);

        // Per-KIND first touch, not per-tile: applyBrush captures Heights for tile T on
        // dab 1, then syncBrushBoundaryHeights captures Heights for T's +X neighbour on
        // the same dab. Neither is re-captured on later dabs, so "before" stays pre-stroke.
        if (::events::terrain::hasStrokeKind(kinds, Kind::Heights) && baseBlock != nullptr
            && !::events::terrain::hasStrokeKind(entry.kinds, Kind::BaseHeights))
        {
            entry.baseHeights = baseBlock->heights;
            entry.kinds |= ::events::terrain::strokeKindBit(Kind::BaseHeights);
        }
        else if (::events::terrain::hasStrokeKind(kinds, Kind::Heights) && baseBlock == nullptr
            && !::events::terrain::hasStrokeKind(entry.kinds, Kind::Heights))
        {
            entry.heightData = tile.heightData;
            entry.kinds |= ::events::terrain::strokeKindBit(Kind::Heights);
        }

        if (::events::terrain::hasStrokeKind(kinds, Kind::Weights)
            && !::events::terrain::hasStrokeKind(entry.kinds, Kind::Weights))
        {
            entry.weightMap = tile.weightMap;
            entry.kinds |= ::events::terrain::strokeKindBit(Kind::Weights);
        }

        if (::events::terrain::hasStrokeKind(kinds, Kind::Holes)
            && !::events::terrain::hasStrokeKind(entry.kinds, Kind::Holes))
        {
            entry.holeMask = tile.holeMask;
            entry.kinds |= ::events::terrain::strokeKindBit(Kind::Holes);
        }
    }

    void TerrainService::beginSurfaceMaskStroke(uint64_t entityId, uint32_t channel,
                                                bool isFirstApplication)
    {
        // Paint target switched mid-drag (Wetness -> Snow): close the open stroke so each
        // channel gets its own undo entry instead of one entry claiming both.
        if (strokeActive && strokeTool == StrokeTool::SurfaceMask
            && !strokeMaskBefore.empty() && strokeMaskChannel != channel)
        {
            finalizeTerrainStroke();
        }

        beginStroke(entityId, StrokeTool::SurfaceMask, isFirstApplication);

        if (!strokeActive || !surfaceMask || !surfaceMask->isValid())
            return;
        if (!strokeMaskBefore.empty())
            return; // already captured for this stroke

        strokeMaskWidth = surfaceMask->width;
        strokeMaskHeight = surfaceMask->height;
        strokeMaskChannel = channel;

        // One byte per texel for the painted channel only. The mask is RGBA8 and a dab
        // writes a single channel, so this is a quarter of the image and 1/8th of a
        // before+after RGBA snapshot.
        const size_t texelCount = surfaceMask->texelCount();
        strokeMaskBefore.resize(texelCount);
        const auto& rgba = surfaceMask->rgba;
        for (size_t texel = 0; texel < texelCount; ++texel)
            strokeMaskBefore[texel] = rgba[texel * terrain::SURFACE_MASK_CHANNELS + channel];
    }

    void TerrainService::accumulateStrokeMaskDirty(
        const terrain::SurfaceMaskBrushApplicator::DirtyRect& rect)
    {
        if (!strokeActive || rect.isEmpty())
            return;

        // add() takes texels but unions AABBs correctly given the two corners, and handles
        // the empty-target case itself.
        strokeMaskDirty.add(rect.minX, rect.minZ);
        strokeMaskDirty.add(rect.maxX, rect.maxZ);
    }

    void TerrainService::discardTerrainStroke()
    {
        strokeBefore.clear();
        strokeMaskBefore.clear();
        strokeMaskDirty = {};
        strokeMaskWidth = 0;
        strokeMaskHeight = 0;
        strokeMaskChannel = 0;
        strokeActive = false;
        strokeTool = StrokeTool::None;
        strokeLabel.clear(); // VK-1653
    }

    size_t TerrainService::finalizeTerrainStroke()
    {
        if (!strokeActive)
            return 0;

        // Cleared up front as a reentrancy guard: PushUndoableCommand dispatches
        // synchronously, and a handler that ends up calling back in here must not see an
        // open stroke.
        //
        // Deliberately NOT gated on saveInProgress, unlike finalizeCaveBrush: the three
        // apply functions already refuse to mutate during a save, so any snapshot we hold
        // describes real dabs that landed before the save started and must still become an
        // undo entry.
        strokeActive = false;
        const StrokeTool tool = strokeTool;
        strokeTool = StrokeTool::None;

        // VK-1653: resolved now because every exit below goes through discardTerrainStroke, which
        // clears the override. Empty means the stroke was opened unnamed, i.e. by an editor brush.
        const std::string label = strokeLabel.empty() ? std::string(strokeLabelFor(tool)) : strokeLabel;

        // VK-1616: the hydraulic brush defers its collider rebuilds to the end of the stroke rather
        // than paying a synchronous, unbudgeted rebuild on every held frame. Drained here, before
        // any of the early-return paths below, so the physics body cannot be left stale.
        flushPendingStrokeColliders();

        auto& dispatcher = events::EventDispatcher::instance();

        if (tool == StrokeTool::SurfaceMask)
        {
            if (strokeMaskBefore.empty() || strokeMaskDirty.isEmpty()
                || !surfaceMask || !surfaceMask->isValid()
                || surfaceMask->width != strokeMaskWidth
                || surfaceMask->height != strokeMaskHeight)
            {
                discardTerrainStroke();
                return 0;
            }

            const uint32_t rectWidth = strokeMaskDirty.maxX - strokeMaskDirty.minX + 1;
            const uint32_t rectHeight = strokeMaskDirty.maxZ - strokeMaskDirty.minZ + 1;

            std::vector<uint8_t> before;
            std::vector<uint8_t> after;
            before.reserve(static_cast<size_t>(rectWidth) * rectHeight);
            after.reserve(static_cast<size_t>(rectWidth) * rectHeight);

            const auto& rgba = surfaceMask->rgba;
            for (uint32_t z = strokeMaskDirty.minZ; z <= strokeMaskDirty.maxZ; ++z)
            {
                const size_t row = static_cast<size_t>(z) * strokeMaskWidth;
                for (uint32_t x = strokeMaskDirty.minX; x <= strokeMaskDirty.maxX; ++x)
                {
                    const size_t texel = row + x;
                    before.push_back(strokeMaskBefore[texel]);
                    after.push_back(rgba[texel * terrain::SURFACE_MASK_CHANNELS + strokeMaskChannel]);
                }
            }

            auto undoCmd = std::make_shared<SurfaceMaskStrokeUndoCommand>(
                strokeMaskChannel, strokeMaskWidth, strokeMaskHeight,
                strokeMaskDirty.minX, strokeMaskDirty.minZ, rectWidth, rectHeight,
                std::move(before), std::move(after), label);

            // VK-1653: a mask entry is one texel rect, not tiles, so it reports 1 when pushed --
            // enough for a caller to tell "an entry exists" from "nothing changed".
            size_t pushed = 0;
            if (undoCmd->hasChanges())
            {
                events::undoredo::PushUndoableCommand pushCmd;
                pushCmd.command = undoCmd;
                dispatcher.execute(pushCmd);
                pushed = 1;
            }

            discardTerrainStroke();
            return pushed;
        }

        if (strokeBefore.empty())
        {
            discardTerrainStroke();
            return 0;
        }

        auto gridIt = terrainGrids.find(strokeEntityId);
        if (gridIt == terrainGrids.end())
        {
            discardTerrainStroke();
            return 0;
        }
        terrain::TerrainGrid* grid = gridIt->second.get();

        auto undoCmd = std::make_shared<TerrainStrokeUndoCommand>(strokeEntityId, label);

        for (auto& [coord, before] : strokeBefore)
        {
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
                continue; // streamed out mid-stroke: nothing left to restore into

            // VK-1645: the post-stroke authoritative plane, or null when this tile is not under
            // a reserved height layer. addTile drops the BaseHeights kind in the null case.
            const terrain::BaseHeightBlock* baseBlock = grid->getHeightLayers().base(coord);
            const std::vector<float>* baseAfter = baseBlock ? &baseBlock->heights : nullptr;

            // addTile drops any kind whose bytes did not actually change, which is what
            // bounds the snapshot: the affected-tile query and the seam helpers both
            // over-report.
            undoCmd->addTile(coord.x, coord.z, before.kinds,
                             std::move(before.heightData),
                             std::move(before.baseHeights),
                             std::move(before.weightMap),
                             std::move(before.holeMask),
                             *tile, baseAfter);
        }

        size_t pushedTiles = 0;
        if (undoCmd->hasChanges())
        {
            events::undoredo::PushUndoableCommand pushCmd;
            pushCmd.command = undoCmd;
            dispatcher.execute(pushCmd);
            pushedTiles = undoCmd->getTileCount();
        }

        discardTerrainStroke();
        return pushedTiles;
    }

    terrain::TerrainTile* TerrainService::tileForRestore(uint64_t terrainEntityId, const terrain::TileCoord& coord)
    {
        const auto gridIt = terrainGrids.find(terrainEntityId);
        if (gridIt == terrainGrids.end())
            return nullptr;

        const auto fail = [&coord]
        {
            throw std::runtime_error(std::format("Tile ({}, {}) cannot be read from the file of the terrain", coord.x,
                                                 coord.z));
        };

        if (!gridIt->second->hasTile(coord))
        {
            if (!isTileInFile(terrainEntityId, coord))
                return nullptr;

            const EntityHandle terrainEntity{terrainEntityId};
            if (!streamInTile(terrainEntity, coord.x, coord.z))
                fail();
            commitStreamingChanges(terrainEntity);
            if (worldModeActive)
            {
                // When its sector is not loaded it leaves again, after the next save if the restore changed it.
                pendingSectorTileActions.push_back({terrainEntityId, coord, false});
                activateTilesForLoadedSectors();
            }
        }

        terrain::TerrainTile* tile = gridIt->second->getTile(coord);
        const auto cacheIt = fileCaches.find(terrainEntityId);
        if (cacheIt != fileCaches.end() && cacheIt->second && !cacheIt->second->ensureHeightsLoaded(*tile))
            fail();
        return tile;
    }

    terrain::TerrainTile* TerrainService::tileForPlantRestore(const terrain::TileCoord& coord, uint64_t& terrainEntityId)
    {
        for (const auto& [entityId, grid] : terrainGrids)
        {
            if (terrain::TerrainTile* tile = grid->getTile(coord))
            {
                terrainEntityId = entityId;
                return tile;
            }
        }

        const auto inFile = std::ranges::find_if(terrainGrids, [&](const auto& entry)
        {
            return isTileInFile(entry.first, coord);
        });
        if (inFile == terrainGrids.end())
            return nullptr;
        terrainEntityId = inFile->first;
        return tileForRestore(terrainEntityId, coord);
    }

    void TerrainService::restoreStrokeState(
        uint64_t entityId, const std::vector<::events::terrain::StrokeTileState>& tiles)
    {
        auto gridIt = terrainGrids.find(entityId);
        if (gridIt == terrainGrids.end())
            return;
        terrain::TerrainGrid* grid = gridIt->second.get();

        auto cacheIt = fileCaches.find(entityId);
        auto fileCache = (cacheIt != fileCaches.end()) ? cacheIt->second : nullptr;

        // Tiles whose collider input (heights and/or hole mask) changed. Weight-only tiles
        // are excluded: the collider is a heightfield built from heights + holeMask, and
        // applyPaintBrush does not rebuild colliders either, so rebuilding on undo would be
        // asymmetric with the forward operation.
        std::vector<terrain::TileCoord> geometryTiles;
        std::vector<terrain::TileCoord> recomposeTiles;
        bool anyTile = false;

        for (const auto& state : tiles)
            tileForRestore(entityId, {state.tileX, state.tileZ});

        for (const auto& state : tiles)
        {
            terrain::TileCoord coord{state.tileX, state.tileZ};
            terrain::TerrainTile* tile = grid->getTile(coord);
            if (!tile)
                continue;

            anyTile = true;
            bool geometryChanged = false;

            // VK-1645. The kind bit records which plane was AUTHORITATIVE at capture time; the
            // destination is resolved from CURRENT coverage. Base blocks are never destroyed
            // within a session, so every combination lands correctly:
            //
            //  captured base, still covered      -> base, recompose. Normal path.
            //  captured base, no longer covered  -> base, recompose with zero layers, so the
            //                                       derived plane ends up equal to the base.
            //  captured derived, now covered     -> base. Writing the derived plane would put
            //                                       the bytes into regenerable data that the
            //                                       next recompose silently erases, i.e. an
            //                                       undo that appears to do nothing.
            const bool capturedBase =
                ::events::terrain::hasStrokeKind(state.kinds, Kind::BaseHeights);
            const bool capturedDerived =
                ::events::terrain::hasStrokeKind(state.kinds, Kind::Heights);
            terrain::BaseHeightBlock* block = grid->getHeightLayers().base(coord);

            if (capturedBase || (capturedDerived && block != nullptr))
            {
                const std::vector<float>& payload =
                    capturedBase ? state.baseHeights : state.heightData;

                // Same size guard as the derived branch: a mismatch means the tile was rebuilt
                // at a different resolution and the snapshot no longer describes it.
                if (block && block->heights.size() == payload.size() && !payload.empty())
                {
                    block->heights = payload;
                    block->dirty = true;
                    recomposeTiles.push_back(coord);
                    geometryChanged = true;
                }
                else if (!block && !payload.empty()
                    && (tile->heightData.empty() || tile->heightData.size() == payload.size()))
                {
                    // Captured as base but the block is gone. Equivalent, since with no base
                    // there are no layers to compose either.
                    tile->heightData = payload;
                    geometryChanged = true;
                }
            }
            else if (capturedDerived)
            {
                // Size guard: if the tile resolution changed between snapshot and restore,
                // writing the old array would resize it under the mesher and the
                // heightfield collider.
                if (tile->heightData.empty() || tile->heightData.size() == state.heightData.size())
                {
                    tile->heightData = state.heightData;
                    geometryChanged = true;
                }
            }

            if (::events::terrain::hasStrokeKind(state.kinds, Kind::Holes))
            {
                // May legitimately be empty ("this tile had no hole mask before the
                // stroke"); the kinds bit is what authorises the write.
                tile->holeMask = state.holeMask;
                tile->topologyDirty = true; // forces the full meshlet rebuild path
                geometryChanged = true;
            }

            if (::events::terrain::hasStrokeKind(state.kinds, Kind::Weights))
            {
                // Same resolution guard as heights: the weight-map resolution tracks the
                // tile vertex count, so a mismatch means the tile was rebuilt at a
                // different resolution and the snapshot no longer describes it.
                if (!tile->hasWeightMap()
                    || tile->weightMap.resolution == state.weightMap.resolution)
                {
                    tile->weightMap = state.weightMap; // channels + resolution + layerIndices
                    tile->weightMapDirty = true;
                    tile->weightMapGPUDirty = true;
                }
            }

            if (geometryChanged)
            {
                tile->isDirty = true;
                tile->setAllLODsDirty();
                geometryTiles.push_back(coord);
            }

            // Incremental save keys off TerrainFileCache::dirtyCoords, which also blocks
            // geometry eviction. Without this an undone tile can be written out stale, or
            // evicted from under a later redo. (restoreCaveState omits this; see VK-1615.)
            if (fileCache)
                fileCache->markDirty(coord);
        }

        if (!anyTile)
            return;

        // Deliberately does NOT re-run syncBrushBoundaryHeights / syncHoleBoundaries. Every
        // tile those helpers wrote is itself in the snapshot, and the pre-stroke state was
        // seam-consistent by construction. Re-averaging a restored boundary against a
        // neighbour that is also being restored in the same pass would drift the seam a
        // little on every undo/redo cycle.
        //
        // VK-1645 does add a recompose for tiles whose AUTHORITATIVE base was restored, and that
        // is not a contradiction: it is a different helper with different properties. It rebuilds
        // derived output from the base and welds seams derived-only, which is mandatory here
        // precisely because restoring the base leaves the derived plane stale and every seam it
        // shares un-welded by construction. It cannot drift anything, because it never writes an
        // authoritative plane and always restarts from the base. It runs BEFORE the collider
        // rebuild below, which reads tile->heightData.
        recomposeAfterAuthoritativeEdit(grid, recomposeTiles);

        EntityHandle entity{entityId};
        if (!geometryTiles.empty())
        {
            rebuildModifiedColliders(entity, grid, geometryTiles); // also marks the terrain unsaved
        }
        else
        {
            // Weights-only: no collider work, but the scene is still unsaved. Mirrors what
            // applyPaintBrush does at the end of a paint stroke.
            markUnsaved(entityId);
        }
    }

    void TerrainService::restoreSurfaceMaskRegion(
        const ::events::terrain::RestoreSurfaceMaskRegionCommand& cmd)
    {
        if (!surfaceMask || !surfaceMask->isValid())
            return;
        if (cmd.channel >= terrain::SURFACE_MASK_CHANNELS)
            return;
        // The mask was recreated or reloaded at a different resolution since the snapshot,
        // so the stored rect no longer addresses the same texels.
        if (surfaceMask->width != cmd.maskWidth || surfaceMask->height != cmd.maskHeight)
            return;
        if (cmd.rectWidth == 0 || cmd.rectHeight == 0)
            return;
        if (cmd.texels.size() != static_cast<size_t>(cmd.rectWidth) * cmd.rectHeight)
            return;
        if (cmd.minX + cmd.rectWidth > surfaceMask->width
            || cmd.minZ + cmd.rectHeight > surfaceMask->height)
            return;

        auto& rgba = surfaceMask->rgba;
        for (uint32_t row = 0; row < cmd.rectHeight; ++row)
        {
            const size_t maskRow = static_cast<size_t>(cmd.minZ + row) * surfaceMask->width;
            const size_t srcRow = static_cast<size_t>(row) * cmd.rectWidth;
            for (uint32_t col = 0; col < cmd.rectWidth; ++col)
            {
                const size_t texel = maskRow + cmd.minX + col;
                rgba[texel * terrain::SURFACE_MASK_CHANNELS + cmd.channel] = cmd.texels[srcRow + col];
            }
        }

        // The existing whole-image re-upload gate; the mask is one texture and a partial
        // copy would need its own staging slice per stroke.
        surfaceMaskPixelsDirty.store(true, std::memory_order_release);
    }
}
