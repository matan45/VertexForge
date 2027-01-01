#include "PostProcessConfigWindow.hpp"
#include "events/EventDispatcher.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "events/render/UpscaleSupportEvents.hpp"
#include "events/project/SceneEvents.hpp"
#include <imgui.h>
#include <string>

namespace windows
{
    namespace
    {
        void drawUnavailable(const char* feature, const postprocess::UpscaleFeatureSupport& support, const char* needs)
        {
            ImGui::PushTextWrapPos(0.0f); // a reason can be longer than the window is wide
            ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "%s is not available: %s. It needs %s.", feature,
                               postprocess::upscaleUnsupportedText(support).c_str(), needs);
            ImGui::PopTextWrapPos();
        }

        void drawUpscaleWarning(const std::string& text)
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(0.9f, 0.8f, 0.1f, 1.0f), "%s", text.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    const postprocess::UpscaleSupport& PostProcessConfigWindow::getUpscaleSupport()
    {
        if (!upscaleSupport.has_value())
        {
            upscaleSupport = events::EventDispatcher::instance().query(events::postprocess::GetUpscaleSupportQuery{});
        }
        return *upscaleSupport;
    }

    void PostProcessConfigWindow::show()
    {
        visible = true;
        if (!settingsLoaded)
        {
            loadSettings();
        }
    }

    void PostProcessConfigWindow::notifySceneLoaded()
    {
        settingsLoaded = false;
        if (visible)
        {
            loadSettings();
        }
    }

    void PostProcessConfigWindow::notifyRenderSettingsChanged()
    {
        if (!isDirty)
        {
            settingsLoaded = false;
        }
    }

    void PostProcessConfigWindow::loadSettings()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        settings = dispatcher.query(events::postprocess::GetPostProcessSettingsQuery{});
        settingsLoaded = true;
        isDirty = false;
    }

    void PostProcessConfigWindow::applySettings()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        // VK-1654: volumetric fog belongs to its own window and the MCP fog tools (weather drives
        // the live copy), so each write keeps the fog block of the copy it replaces instead of the
        // one this window loaded when it opened.
        events::postprocess::ApplyPostProcessSettingsCommand settingsCmd;
        settingsCmd.settings = settings;
        settingsCmd.settings.volumetricFog =
            dispatcher.query(events::postprocess::GetPostProcessSettingsQuery{}).volumetricFog;
        dispatcher.execute(settingsCmd);

        auto renderSettings = dispatcher.query(events::scene::GetRenderSettingsQuery{});
        const auto sceneFog = renderSettings.postProcess.volumetricFog;
        renderSettings.postProcess = settings;
        renderSettings.postProcess.volumetricFog = sceneFog;
        events::scene::SetRenderSettingsCommand sceneCmd;
        sceneCmd.settings = renderSettings;
        dispatcher.execute(sceneCmd);

        isDirty = false;
    }

    void PostProcessConfigWindow::resetToDefaults()
    {
        settings = postprocess::PostProcessSettings::createDefault();
        isDirty = true;
    }

    void PostProcessConfigWindow::drawToneMappingSection()
    {
        if (ImGui::CollapsingHeader("Tone Mapping", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Tone Mapping", &settings.toneMapping.enabled))
            {
                isDirty = true;
            }

            if (settings.toneMapping.enabled)
            {
                ImGui::Spacing();

                const char* modeItems[] = {"ACES", "Reinhard", "Uncharted2", "Linear", "Gran Turismo", "AgX", "Khronos PBR Neutral"};
                int currentMode = static_cast<int>(settings.toneMapping.mode);
                if (ImGui::Combo("Mode", &currentMode, modeItems, 7))
                {
                    settings.toneMapping.mode = static_cast<postprocess::ToneMappingMode>(currentMode);
                    isDirty = true;
                }

                if (ImGui::Checkbox("Auto Exposure", &settings.autoExposure.enabled))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Automatically adjusts exposure based on scene luminance.\nSimulates human eye adaptation.");
                }

                if (settings.autoExposure.enabled)
                {
                    ImGui::Indent(10.0f);

                    if (ImGui::DragFloat("Min Exposure", &settings.autoExposure.minExposure, 0.01f, 0.01f, 1.0f, "%.2f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Minimum allowed exposure value.\nPrevents the scene from becoming too dark.");
                    }

                    if (ImGui::DragFloat("Max Exposure##ae", &settings.autoExposure.maxExposure, 0.1f, 1.0f, 20.0f, "%.1f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Maximum allowed exposure value.\nPrevents the scene from becoming too bright.");
                    }

                    if (ImGui::DragFloat("Adapt Speed Up", &settings.autoExposure.adaptSpeedUp, 0.1f, 0.1f, 10.0f, "%.1f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Adaptation rate when the scene gets brighter (the exposure falls), per second; higher is faster.\n95%% of a change takes about 3 / rate seconds.");
                    }

                    if (ImGui::DragFloat("Adapt Speed Down", &settings.autoExposure.adaptSpeedDown, 0.1f, 0.1f, 10.0f, "%.1f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Adaptation rate when the scene gets darker (the exposure rises), per second; higher is faster.\n95%% of a change takes about 3 / rate seconds.");
                    }

                    if (ImGui::DragFloat("Exposure Compensation", &settings.autoExposure.exposureCompensation, 0.1f, -5.0f, 5.0f, "%.1f EV"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Artistic offset in EV stops.\nPositive = brighter, Negative = darker.");
                    }

                    if (ImGui::DragFloat("Low Percentile", &settings.autoExposure.lowPercentile, 0.01f, 0.0f, 0.5f, "%.2f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Excludes the darkest pixels from the average.\nHigher values ignore more shadow areas.");
                    }

                    if (ImGui::DragFloat("High Percentile", &settings.autoExposure.highPercentile, 0.01f, 0.5f, 1.0f, "%.2f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Excludes the brightest pixels from the average.\nLower values ignore more highlight areas (sun, specular).");
                    }

                    ImGui::Unindent(10.0f);
                }
                else
                {
                    if (ImGui::DragFloat("Exposure", &settings.toneMapping.exposure, 0.01f, 0.01f, 10.0f, "%.2f"))
                    {
                        isDirty = true;
                    }
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Controls scene brightness before tone mapping.");
                    }
                }

                if (ImGui::DragFloat("Contrast", &settings.toneMapping.contrast, 0.01f, 0.5f, 2.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Adjusts contrast around mid-gray.\n1.0 = neutral, >1.0 = more contrast, <1.0 = less contrast.");
                }

                if (ImGui::DragFloat("Gamma", &settings.toneMapping.gamma, 0.01f, 1.0f, 3.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Display gamma correction.\n2.2 is standard for most monitors.");
                }

                if (ImGui::DragFloat("Toe", &settings.toneMapping.toe, 0.01f, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Shadow curve strength.\n0.0 = neutral, higher = darker shadows with more contrast.");
                }

                if (ImGui::DragFloat("Shoulder", &settings.toneMapping.shoulder, 0.01f, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Highlight curve strength.\n0.0 = neutral, higher = softer highlight rolloff.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }


    void PostProcessConfigWindow::drawUpscaleSection()
    {
        if (ImGui::CollapsingHeader("Upscaling (DLSS)"))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Upscaling", &settings.upscale.enabled))
                isDirty = true;

            if (settings.upscale.enabled)
            {
                ImGui::Spacing();

                const char* qualityNames[] = {"Native (DLAA)", "Quality (1.5x)", "Balanced (1.7x)", "Performance (2.0x)", "Ultra Performance (3.0x)"};
                int currentQuality = static_cast<int>(settings.upscale.quality);
                if (ImGui::Combo("Quality", &currentQuality, qualityNames, IM_ARRAYSIZE(qualityNames)))
                {
                    settings.upscale.quality = static_cast<postprocess::UpscaleQuality>(currentQuality);
                    isDirty = true;
                }

                ImGui::Spacing();
                ImGui::SeparatorText("Status");

                auto& dispatcher = events::EventDispatcher::instance();
                auto status = dispatcher.query(events::postprocess::GetUpscaleStatusQuery{});
                const postprocess::UpscaleResults results =
                    dispatcher.query(events::postprocess::GetUpscaleResultsQuery{});

                ImGui::Text("Streamline: %s", status.streamlineAvailable ? "Available" : "Not Available");
                ImGui::Text("DLSS: %s", status.dlssSupported ? "Supported" : "Not Supported");
                ImGui::Text("Ray Reconstruction (DLSS 3.5): %s",
                            status.dlssRRSupported ? "Supported" : "Not Supported");
                ImGui::Text("Active: %s", status.activeMode == postprocess::UpscaleMode::DLSS ? "DLSS" : "Off");

                if (status.renderWidth > 0 && status.displayWidth > 0)
                {
                    ImGui::Text("Render: %ux%u -> Display: %ux%u",
                                status.renderWidth, status.renderHeight,
                                status.displayWidth, status.displayHeight);
                }

                if (status.activeMode != postprocess::UpscaleMode::Off)
                {
                    if (!results.superResolution.empty())
                        drawUpscaleWarning("Streamline refuses DLSS (" + results.superResolution +
                                           "); the image is only scaled up.");
                    if (results.overVideoMemoryBudget)
                        drawUpscaleWarning("DLSS runs, but " + std::string(postprocess::overVideoMemoryBudgetText) + ".");
                }

                if (settings.upscale.enabled && !status.streamlineAvailable)
                {
                    ImGui::TextColored(ImVec4(0.9f, 0.8f, 0.1f, 1.0f),
                        "NVIDIA Streamline did not start; see the log.");
                }

                // Frame Generation (DLSS 3) — inside upscale section
                if (settings.upscale.enabled)
                {
                    ImGui::Spacing();
                    ImGui::SeparatorText("Frame Generation (DLSS 3)");

                    bool canEnableFrameGen = status.dlssGSupported;
                    if (!canEnableFrameGen) ImGui::BeginDisabled();
                    if (ImGui::Checkbox("Enable Frame Generation", &settings.frameGen.enabled))
                        isDirty = true;
                    if (!canEnableFrameGen)
                    {
                        ImGui::EndDisabled();
                        drawUnavailable("Frame Generation", getUpscaleSupport().frameGeneration,
                                        "an RTX 40 series GPU or newer");
                    }

                    if (settings.frameGen.enabled)
                    {
                        const char* multiplierNames[] = {"2x (1 generated)", "3x (2 generated)", "4x (3 generated)"};
                        int currentMultiplier = static_cast<int>(settings.frameGen.numFramesToGenerate) - 1;
                        if (currentMultiplier < 0) currentMultiplier = 0;
                        if (ImGui::Combo("Frame Multiplier", &currentMultiplier, multiplierNames, IM_ARRAYSIZE(multiplierNames)))
                        {
                            settings.frameGen.numFramesToGenerate = static_cast<uint32_t>(currentMultiplier + 1);
                            isDirty = true;
                        }

                        ImGui::Text("DLSS-G: %s", status.dlssGSupported ? "Supported" : "Not Supported");
                        // The live setting: the checkbox above may not be applied yet.
                        const bool requested =
                            dispatcher.query(events::postprocess::GetPostProcessSettingsQuery{}).frameGen.enabled;
                        if (services::frameGenRefused(status, requested) && !results.frameGeneration.empty())
                            ImGui::Text("Frame Gen: Refused (%s)", results.frameGeneration.c_str());
                        else
                            ImGui::Text("Frame Gen: %s", status.frameGenActive ? "Active" : "Off");
                    }
                }

                // Ray Reconstruction (DLSS 3.5) — AI denoiser for ray-traced effects (VK-1245).
                // Replaces the standard DLSS upscaler when on; auto-enabled when DLSS + RT are
                // both active so users get the better path by default.
                if (settings.upscale.enabled)
                {
                    ImGui::Spacing();
                    ImGui::SeparatorText("Ray Reconstruction (DLSS 3.5)");

                    bool canEnableRR = status.dlssRRSupported;
                    if (!canEnableRR) ImGui::BeginDisabled();
                    if (ImGui::Checkbox("Enable Ray Reconstruction", &settings.upscale.rayReconstruction))
                        isDirty = true;
                    if (!canEnableRR)
                    {
                        ImGui::EndDisabled();
                        drawUnavailable("Ray Reconstruction", getUpscaleSupport().rayReconstruction, "an RTX GPU");
                    }

                    if (settings.upscale.rayReconstruction && canEnableRR)
                    {
                        if (ImGui::Checkbox("Force traditional denoiser (A/B)",
                                            &settings.upscale.forceTraditionalDenoiser))
                            isDirty = true;
                        ImGui::SetItemTooltip("Keeps the engine's RT shadow denoiser running so you "
                            "can compare it against DLSS-D denoising.");
                    }

                    if (status.dlssRRFallback)
                    {
                        drawUpscaleWarning("Ray Reconstruction stopped (" + results.rayReconstruction +
                                           "); standard DLSS runs.");
                    }
                    else
                    {
                        ImGui::Text("Ray Reconstruction: %s",
                                    status.dlssRRActive ? "Active"
                                    : (status.dlssRRSupported ? "Inactive" : "Not Supported"));
                    }
                }
            }

            // Reflex / Low Latency — NVIDIA-only, independent of upscaling. Always shown so the
            // user can reduce latency without DLSS. Required (and forced on) by Frame Generation.
            {
                ImGui::Spacing();
                ImGui::SeparatorText("Reflex / Low Latency");

                auto& dispatcher = events::EventDispatcher::instance();
                auto status = dispatcher.query(events::postprocess::GetUpscaleStatusQuery{});

                bool canEnableReflex = status.reflexSupported;
                if (!canEnableReflex) ImGui::BeginDisabled();
                if (ImGui::Checkbox("Enable Reflex", &settings.reflex.enabled))
                    isDirty = true;
                if (!canEnableReflex)
                {
                    ImGui::EndDisabled();
                    drawUnavailable("Reflex", getUpscaleSupport().reflex, "an NVIDIA GPU");
                }

                if (settings.reflex.enabled && canEnableReflex)
                {
                    const char* reflexModeNames[] = {"On (Low Latency)", "On + Boost"};
                    // settings.reflex.mode is On(1) or OnBoost(2); map to 0/1 for the combo.
                    int currentReflexMode = (settings.reflex.mode == postprocess::ReflexMode::OnBoost) ? 1 : 0;
                    if (ImGui::Combo("Reflex Mode", &currentReflexMode, reflexModeNames, IM_ARRAYSIZE(reflexModeNames)))
                    {
                        settings.reflex.mode = (currentReflexMode == 1)
                            ? postprocess::ReflexMode::OnBoost
                            : postprocess::ReflexMode::On;
                        isDirty = true;
                    }
                }

                const char* activeReflex = "Off";
                if (status.reflexActive)
                    activeReflex = (status.reflexMode == postprocess::ReflexMode::OnBoost) ? "On + Boost" : "On";
                ImGui::Text("Reflex: %s", activeReflex);

                if (status.latencyValid)
                {
                    ImGui::Text("GPU frame: %.2f ms", status.gpuFrameTimeUs / 1000.0f);
                    if (status.totalLatencyUs > 0)
                        ImGui::Text("Total latency: %.2f ms", status.totalLatencyUs / 1000.0f);
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::drawBloomSection()
    {
        if (ImGui::CollapsingHeader("Bloom", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Bloom", &settings.bloom.enabled))
            {
                isDirty = true;
            }

            if (settings.bloom.enabled)
            {
                ImGui::Spacing();

                if (ImGui::DragFloat("Threshold", &settings.bloom.threshold, 0.01f, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Brightness threshold for bloom extraction.\nLower values = more bloom (LDR scenes need ~0.5-0.8).");
                }

                if (ImGui::DragFloat("Intensity##bloom", &settings.bloom.intensity, 0.01f, 0.0f, 2.0f, "%.2f"))
                {
                    isDirty = true;
                }

                if (ImGui::DragFloat("Radius##bloom", &settings.bloom.radius, 0.01f, 0.0f, 2.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Controls how far bloom spreads from bright areas.");
                }

                int passes = static_cast<int>(settings.bloom.passes);
                if (ImGui::SliderInt("Passes", &passes, 1, 10))
                {
                    settings.bloom.passes = static_cast<uint32_t>(passes);
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Number of blur passes.\nMore passes = smoother and wider bloom.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::drawVignetteSection()
    {
        if (ImGui::CollapsingHeader("Vignette", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Vignette", &settings.vignette.enabled))
            {
                isDirty = true;
            }

            if (settings.vignette.enabled)
            {
                ImGui::Spacing();

                if (ImGui::SliderFloat("Intensity##vignette", &settings.vignette.intensity, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }

                if (ImGui::SliderFloat("Radius##vignette", &settings.vignette.radius, 0.0f, 1.5f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Controls where the vignette starts from the center.");
                }

                if (ImGui::SliderFloat("Softness", &settings.vignette.softness, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Controls the smoothness of the vignette falloff.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::drawChromaticAberrationSection()
    {
        if (ImGui::CollapsingHeader("Chromatic Aberration", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Chromatic Aberration", &settings.chromaticAberration.enabled))
            {
                isDirty = true;
            }

            if (settings.chromaticAberration.enabled)
            {
                ImGui::Spacing();

                if (ImGui::DragFloat("Intensity##ca", &settings.chromaticAberration.intensity, 0.001f, 0.0f, 0.05f, "%.4f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Controls the amount of color channel separation.\nHigher values create a stronger lens distortion effect.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::drawFilmGrainSection()
    {
        if (ImGui::CollapsingHeader("Film Grain", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable Film Grain", &settings.filmGrain.enabled))
            {
                isDirty = true;
            }

            if (settings.filmGrain.enabled)
            {
                ImGui::Spacing();

                if (ImGui::DragFloat("Intensity##grain", &settings.filmGrain.intensity, 0.01f, 0.0f, 1.0f, "%.2f"))
                {
                    isDirty = true;
                }

                if (ImGui::DragFloat("Size", &settings.filmGrain.size, 0.1f, 0.5f, 5.0f, "%.1f"))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Controls the size of the grain particles.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::drawFXAASection()
    {
        if (ImGui::CollapsingHeader("Anti-Aliasing (FXAA)", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Indent(10.0f);

            if (ImGui::Checkbox("Enable FXAA", &settings.fxaa.enabled))
            {
                isDirty = true;
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Fast approximate anti-aliasing (FXAA 3.11) over the tone-mapped image.\n"
                                  "Works on any GPU and can be combined with MSAA.");
            }

            if (settings.fxaa.enabled)
            {
                ImGui::Spacing();

                const char* qualityNames[] = {"Low", "Medium", "High", "Ultra"};
                int currentQuality = static_cast<int>(settings.fxaa.quality);
                if (ImGui::Combo("Quality##fxaa", &currentQuality, qualityNames, IM_ARRAYSIZE(qualityNames)))
                {
                    settings.fxaa.quality = static_cast<postprocess::FXAAQuality>(currentQuality);
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("FXAA 3.11 preset: Low = 10, Medium = 12 (FXAA's default), High = 29, Ultra = 39.\n"
                                      "Higher presets follow long edges further and cost more.");
                }

                // The ranges are FXAA 3.11's tuning limits, the same the scene loader and render_settings_set
                // accept. AlwaysClamp bounds Ctrl+Click input, and each format keeps enough decimals that the
                // slider's round-to-format never leaves the range (0.0312 shown as %.3f would store 0.031).
                if (ImGui::SliderFloat("Subpixel##fxaa", &settings.fxaa.subpixel, 0.0f, 1.0f, "%.2f",
                                       ImGuiSliderFlags_AlwaysClamp))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Sub-pixel aliasing removal.\n0 = off (sharpest), 0.75 = default, 1 = softest.");
                }

                if (ImGui::SliderFloat("Edge Threshold##fxaa", &settings.fxaa.edgeThreshold, 0.063f, 0.333f, "%.3f",
                                       ImGuiSliderFlags_AlwaysClamp))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Minimum local contrast to anti-alias, relative to the brightest neighbour.\n"
                                      "Lower = more edges, slower (0.125 = high quality, 0.166 = FXAA's default).");
                }

                if (ImGui::SliderFloat("Edge Threshold Min##fxaa", &settings.fxaa.edgeThresholdMin, 0.0312f, 0.0833f,
                                       "%.4f", ImGuiSliderFlags_AlwaysClamp))
                {
                    isDirty = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Skips dark areas whose contrast is below this value.\n"
                                      "0.0312 = processes the most, 0.0833 = fastest.");
                }

                // The upscaler that actually runs, not just the request (DLSS needs an RTX GPU).
                auto& dispatcher = events::EventDispatcher::instance();
                const auto upscaleStatus = dispatcher.query(events::postprocess::GetUpscaleStatusQuery{});
                if (upscaleStatus.activeMode != postprocess::UpscaleMode::Off)
                {
                    ImGui::TextDisabled("Runs after DLSS / DLAA, which already anti-alias: FXAA only softens the image.");
                }
            }

            ImGui::Unindent(10.0f);
        }
    }

    void PostProcessConfigWindow::draw()
    {
        if (!visible)
        {
            return;
        }

        // VK-1654: notifyRenderSettingsChanged() only marks the copy stale; reload it here.
        if (!settingsLoaded)
        {
            loadSettings();
        }

        ImGui::SetNextWindowSize(ImVec2(400, 500), ImGuiCond_FirstUseEver);

        if (ImGui::Begin("Post Process Configuration", &visible))
        {
            if (ImGui::Checkbox("Enable Post Processing", &settings.enabled))
            {
                isDirty = true;
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            drawToneMappingSection();
            drawUpscaleSection();
            drawFXAASection();
            drawBloomSection();
            drawVignetteSection();
            drawChromaticAberrationSection();
            drawFilmGrainSection();
            drawDepthOfFieldSection();
            drawSSAOSection();
            drawEdgeDetectionSection();
            drawColorGradingSection();
            drawUnderwaterSection();
            drawSSRSection();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            if (ImGui::Button("Apply", ImVec2(80, 0)))
            {
                applySettings();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reload", ImVec2(80, 0)))
            {
                loadSettings();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset Defaults", ImVec2(100, 0)))
            {
                resetToDefaults();
            }

            if (isDirty)
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.0f, 1.0f), "(Modified)");
            }
        }
        ImGui::End();
    }

}
