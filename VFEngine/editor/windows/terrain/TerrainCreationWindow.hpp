#pragma once
#include "nfd/FileDialog.hpp"
#include "data/EntityHandle.hpp"
#include "data/TerrainData.hpp"
#include "data/TerrainSaveJob.hpp"
#include <string>
#include <vector>
#include <array>

namespace windows
{
    class TerrainCreationWindow
    {
    private:
        bool visible = false;
        nfd::FileDialog fileDialog;

        int tilesX = 4;
        int tilesZ = 4;
        int resolutionIndex = 0;
        float worldTileSize = 32.0f;
        float maxHeight = 100.0f;
        float minHeight = -10.0f;
        std::string heightmapPath;

        bool useTiledHeightmaps = false;
        int regionsX = 1;
        int regionsZ = 1;
        std::vector<std::string> regionFiles; // regionsX * regionsZ file paths

        bool creationInProgress = false;
        float creationProgress = 0.0f;
        std::string creationStage;

        bool pendingSaveDialog = false;
        services::EntityHandle createdTerrainEntity;
        services::TerrainSaveJob saveJob;
        std::string loadError;

    public:
        void draw();

        void show();

    private:
        void resetDefaults();
        void createTerrain();
        void browseHeightmap();
        void browseRegionHeightmap(size_t cellIndex);
        void drawTiledHeightmapUI();
        void rebuildRegionGrid();
        bool loadTerrain(); // false also when the user picks no file
        void pollTerrainCreation();
        void promptSaveAfterCreation();
        void pollSave();
        void finishSave(bool saved);
    };
}
