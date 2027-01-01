#pragma once

#include "TerrainService.hpp"
#include "components/TerrainComponents.hpp"

#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace services
{
    // A terrain with unsaved work, from Play to Stop. While its entity lives its parts stay in the maps of the service, so
    // Play costs no copy of the ground.
    struct TerrainService::KeptTerrain
    {
        // What the game's first write to a tile replaced. The heights are the derived ones: a game edit never touches the
        // base of a height layer.
        struct TileBeforeGame
        {
            StrokeTileBefore data;
            // The renderer had released the tile from memory, so its file has all of it.
            bool isInFile = false;
        };

        EntityHandle liveEntity; // invalid once it is gone
        uint64_t entityUuid = 0;
        components::TerrainComponent component; // as it was when Play started
        std::optional<components::TerrainColliderComponent> collider;
        bool ownsSurfaceMask = false;
        std::unordered_set<terrain::TileCoord, terrain::TileCoordHash> tilesBeforePlay; // with what was queued
        std::unordered_map<terrain::TileCoord, TileBeforeGame, terrain::TileCoordHash> beforeGame;

        // Only when its entity is gone.
        std::unique_ptr<terrain::TerrainGrid> grid;
        std::shared_ptr<terrain::TerrainFileCache> fileCache;
        std::unique_ptr<terrain::TerrainWorldStreamer> streamer;
        TerrainPlantFiles plants;
    };

    struct TerrainService::PlaySession
    {
        std::vector<KeptTerrain> terrains;
        std::vector<foliage::FoliageType> foliagePalette;
        vegetation::ScatterProfile foliageScatterProfile;
    };
}
