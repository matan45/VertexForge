#pragma once
#include "data/EntityHandle.hpp"
#include "data/TerrainData.hpp"
#include "data/TerrainSaveJob.hpp"
#include "nfd/FileDialog.hpp"
#include <string>

namespace windows::details {

    class TerrainDrawer {
    public:
        bool draw(services::EntityHandle handle);

        // In every frame, whatever is selected: the end of a save unlocks the terrain.
        void pollSave();

    private:
        void drawInfo(const services::TerrainData& terrain);
        void drawSaveLoad(services::EntityHandle handle, const services::TerrainData& terrain);
        void drawGridExpansion(services::EntityHandle handle);
        void drawStreaming(services::EntityHandle handle);
        void drawSurfaceMask(services::EntityHandle handle); // VK-1614
        void drawPhysics(services::EntityHandle handle, const services::TerrainData& terrain);
        void startSave(services::EntityHandle handle, const std::string& path);
        void startSaveAs(services::EntityHandle handle);
        void startLoad();
        void showSaveResult(bool saved);
        void showStatus(const std::string& text, bool isError);

        services::TerrainSaveJob saveJob;
        std::string statusMessage;
        bool statusIsError = false;
        int statusFrameCounter = 0;
        nfd::FileDialog fileDialog;

        int pendingTileX = 0;
        int pendingTileZ = 0;

        // VK-1614: resolution for a newly created surface mask. Index into the labels in
        // drawSurfaceMask, not a raw value, so the UI cannot request a non-power-of-two.
        int surfaceMaskResIndex = 1;
    };

}
