#pragma once
#include "postprocess/PostProcessTypes.hpp"
#include "postprocess/UpscaleSupport.hpp"

#include <optional>

namespace windows
{
    class PostProcessConfigWindow
    {
    private:
        bool visible = false;
        postprocess::PostProcessSettings settings = postprocess::PostProcessSettings::createDefault();
        bool settingsLoaded = false;
        bool isDirty = false;
        std::optional<postprocess::UpscaleSupport> upscaleSupport;

        // VK-1821: why a feature is unsupported. It never changes after startup, so the engine is asked once.
        const postprocess::UpscaleSupport& getUpscaleSupport();
        void drawToneMappingSection();
        void drawUpscaleSection();
        void drawFXAASection();
        void drawBloomSection();
        void drawVignetteSection();
        void drawChromaticAberrationSection();
        void drawFilmGrainSection();
        void drawDepthOfFieldSection();
        void drawSSAOSection();
        void drawEdgeDetectionSection();
        void drawColorGradingSection();
        void drawUnderwaterSection();
        void drawSSRSection();
        void loadSettings();
        void applySettings();
        void resetToDefaults();

    public:
        void draw();
        void show();
        void notifySceneLoaded();
        void notifyRenderSettingsChanged();
    };
}
