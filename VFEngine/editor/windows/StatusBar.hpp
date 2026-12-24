#pragma once
#include "events/EventDispatcher.hpp"
#include "config/EditorPreferences.hpp"
#include "stats/FrameDrawStats.hpp" // render::DrawCategory / FrameDrawStats::kCount
#include <array>
#include <cstdint>
#include <string>

struct ImGuiViewport;

namespace editor
{
    class EditorMcpHost;
}

namespace windows
{
    class StatusBar
    {
    private:
        float height = 24.0f;
        float refreshTimer = 0.0f;
        static constexpr float refreshInterval = 0.25f;

        uint32_t cachedDrawCalls = 0;
        std::array<uint32_t, render::FrameDrawStats::kCount> cachedDrawCallsByCategory = {};
        uint64_t cachedVramMB = 0;
        std::string currentSceneName;

        float smoothedViewportFps = 0.0f;          // 0 = uninitialized
        static constexpr float fpsEmaAlpha = 0.1f; // ~90% response in ~22 frames @60fps

        // VSync (Fifo present mode) caps the presented frame to the refresh interval;
        // when on, the viewport frame time is floored so the FPS matches the Runtime cap.
        bool vsyncEnabled = false;
        uint32_t refreshHz = 0;

        config::DebugSettings debugSettings;

        // VK-1650: owned by EditorHandler, outlives this bar. Null = no indicator.
        const editor::EditorMcpHost* mcpHost = nullptr;

        events::SubscriptionToken sceneLoadedToken;
        events::SubscriptionToken sceneSavedToken;
        events::SubscriptionToken sceneClearedToken;
        events::SubscriptionToken settingsChangedToken;
        events::SubscriptionToken displaySettingsToken;

    public:
        StatusBar();
        ~StatusBar();

        void draw(const ImGuiViewport* viewport);
        float getHeight() const { return height; }
        void setMcpHost(const editor::EditorMcpHost* host) { mcpHost = host; }

    private:
        void drawMcpStatus();
    };
}
