#pragma once

namespace services
{
    struct TerrainUnsavedState
    {
        bool saveDirty = false;
        bool hasDirtyTiles = false; // the next save would write tiles
        bool fileExists = false;    // false for a terrain without a path too
        bool ownsSurfaceMask = false;
    };

    // VK-1978: Stop reads the terrains of the edited scene from their files, so a terrain with anything that its file does
    // not hold must stay in memory over Play. No scene load brings the surface mask back.
    [[nodiscard]] constexpr bool mustOutlivePlay(const TerrainUnsavedState& state)
    {
        return state.saveDirty || state.hasDirtyTiles || !state.fileExists || state.ownsSurfaceMask;
    }
}
