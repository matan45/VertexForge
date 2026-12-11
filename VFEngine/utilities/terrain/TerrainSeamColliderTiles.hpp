#pragma once

#include "TerrainTypes.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>

// Which tiles owe a physics collider rebuild after an edit, seam welds included. Header-only so the
// editor brushes, the runtime edit drain and the Tests project share one rule
// (test_terrain_seam_collider_tiles.cpp).
namespace terrain
{
    enum class SeamWeld : uint8_t
    {
        // TerrainService::syncBrushBoundaryHeights: averages each edited tile's last column/row
        // into its +X / +Z neighbour.
        Heights,
        // TerrainService::syncHoleBoundaries: copies each edited tile's border quads into all
        // four neighbours.
        Holes
    };

    // VK-1745: appends every edited tile and the neighbours its seam weld writes, each once, in
    // first-seen order (self, then +X, -X, +Z, -Z as the weld kind allows). The welds change
    // neighbour heights/holes that the caller's own list does not name, and a collider left out
    // here stays at its old shape: a cliff or a hole edge out of step at the tile border.
    inline void appendSeamColliderTiles(std::vector<TileCoord>& out,
                                        const std::vector<TileCoord>& editedTiles,
                                        SeamWeld weld)
    {
        auto addUnique = [&out](const TileCoord& coord)
        {
            if (std::find(out.begin(), out.end(), coord) == out.end())
                out.push_back(coord);
        };

        for (const TileCoord& coord : editedTiles)
        {
            addUnique(coord);
            addUnique(TileCoord{coord.x + 1, coord.z});
            if (weld == SeamWeld::Holes)
                addUnique(TileCoord{coord.x - 1, coord.z});
            addUnique(TileCoord{coord.x, coord.z + 1});
            if (weld == SeamWeld::Holes)
                addUnique(TileCoord{coord.x, coord.z - 1});
        }
    }

    [[nodiscard]] inline std::vector<TileCoord> seamColliderTiles(const std::vector<TileCoord>& editedTiles,
                                                                  SeamWeld weld)
    {
        std::vector<TileCoord> out;
        out.reserve(editedTiles.size() * (weld == SeamWeld::Holes ? 5 : 3));
        appendSeamColliderTiles(out, editedTiles, weld);
        return out;
    }
}
