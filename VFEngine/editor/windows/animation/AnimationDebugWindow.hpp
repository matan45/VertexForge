#pragma once
#include "imguiHandler/ImguiWindow.hpp"
#include <cstdint>

namespace windows
{
    class AnimationDebugWindow : public controllers::imguiHandler::ImguiWindow
    {
    private:
        bool visible = false;
        float refreshTimer = 0.0f;
        static constexpr float REFRESH_INTERVAL = 0.25f;

        struct CachedStats
        {
            uint32_t totalAnimators = 0;
            uint32_t culledEntities = 0;
            uint32_t lodCounts[4] = {0, 0, 0, 0};
            uint32_t lodIntervals[3] = {1, 2, 6}; // frames between two poses
        };

        CachedStats stats;

    public:
        AnimationDebugWindow() = default;
        ~AnimationDebugWindow() override = default;

        void draw() override;
        void show() { visible = true; }

    private:
        void refreshData();
    };
}
