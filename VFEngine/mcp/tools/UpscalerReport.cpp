#include "UpscalerReport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "events/render/UpscaleSupportEvents.hpp"

#include <cstdint>
#include <stdexcept>
#include <utility>

namespace mcp::tools::env
{
    namespace
    {
        using ::postprocess::ReflexMode;
        using ::postprocess::UpscaleFeatureSupport;
        using ::postprocess::UpscaleMode;
        using ::postprocess::UpscaleResults;
        using ::postprocess::UpscaleSupport;

        const char* const streamlineOffText = "NVIDIA Streamline did not start (see logs_read)";
        const char* const unsupportedText = "it is not supported on this GPU or driver";

        // nullopt when no handler is registered.
        template <typename Query>
        auto queryIfHandled(const Query& query)
            -> std::optional<decltype(events::EventDispatcher::instance().query(query))>
        {
            try
            {
                return events::EventDispatcher::instance().query(query);
            }
            catch (const std::runtime_error&)
            {
                return std::nullopt;
            }
        }

        // Why a feature is unsupported; nullopt when it is supported or the cause is not known. Needs a status.
        std::optional<std::string> unsupportedReason(bool supported, const UpscalerState& state,
                                                     UpscaleFeatureSupport UpscaleSupport::* feature)
        {
            if (supported)
            {
                return std::nullopt;
            }
            if (!state.status->streamlineAvailable)
            {
                return std::string(streamlineOffText);
            }
            if (!state.support.has_value())
            {
                return std::nullopt;
            }
            std::string text = ::postprocess::upscaleUnsupportedText((*state.support).*feature);
            return text.empty() ? std::nullopt : std::optional<std::string>(std::move(text));
        }

        // The Streamline result that stopped a feature; nullopt while none did or none is known.
        std::optional<std::string> refusal(const UpscalerState& state, std::string UpscaleResults::* feature)
        {
            if (!state.results.has_value() || ((*state.results).*feature).empty())
            {
                return std::nullopt;
            }
            return (*state.results).*feature;
        }

        // " (ErrorX)" for the end of a clause, or nothing.
        std::string refusalSuffix(const UpscalerState& state, std::string UpscaleResults::* feature)
        {
            const std::optional<std::string> result = refusal(state, feature);
            return result.has_value() ? " (" + *result + ")" : std::string();
        }

        nlohmann::json textOrNull(const std::optional<std::string>& text)
        {
            return text.has_value() ? nlohmann::json(*text) : nlohmann::json(nullptr);
        }

        nlohmann::json resolutionJson(uint32_t width, uint32_t height)
        {
            return width > 0 && height > 0 ? nlohmann::json::array({width, height}) : nlohmann::json(nullptr);
        }

        // 0 = Streamline reported no measurement.
        nlohmann::json measuredUs(uint32_t microseconds)
        {
            return microseconds > 0 ? nlohmann::json(microseconds) : nlohmann::json(nullptr);
        }

        bool upscalerRequested(const PostProcessSettings& live)
        {
            return live.upscale.enabled && live.upscale.mode != UpscaleMode::Off;
        }

        // As the engine reads the setting: an enabled Reflex whose mode is Off runs as On.
        ReflexMode requestedReflexMode(const ReflexSettings& reflex)
        {
            if (!reflex.enabled)
            {
                return ReflexMode::Off;
            }
            return reflex.mode == ReflexMode::OnBoost ? ReflexMode::OnBoost : ReflexMode::On;
        }

        // effectiveReflexFor (graphics FrameGenDecision.hpp) forces Reflex on exactly in this case.
        bool reflexForced(const PostProcessSettings& live, const services::UpscaleStatus& status)
        {
            return status.frameGenActive && status.reflexActive && !live.reflex.enabled;
        }

        bool rayReconstructionRefused(const PostProcessSettings& live, const services::UpscaleStatus& status)
        {
            return live.upscale.rayReconstruction && status.dlssRRSupported && status.dlssRRFallback;
        }

        bool reflexRefused(const PostProcessSettings& live, const services::UpscaleStatus& status)
        {
            return live.reflex.enabled && status.reflexSupported && !status.reflexActive;
        }
    }

    UpscalerState queryUpscalerState()
    {
        UpscalerState state;
        state.status = queryIfHandled(events::postprocess::GetUpscaleStatusQuery{});
        state.support = queryIfHandled(events::postprocess::GetUpscaleSupportQuery{});
        state.results = queryIfHandled(events::postprocess::GetUpscaleResultsQuery{});
        return state;
    }

    bool upscalerActive(const PostProcessSettings& live, const UpscalerState& state)
    {
        return state.status.has_value() ? state.status->activeMode != UpscaleMode::Off : upscalerRequested(live);
    }

    nlohmann::json upscalerJson(const PostProcessSettings& live, const UpscalerState& state)
    {
        nlohmann::json out{
            {"requested", upscalerRequested(live)},
            {"quality", enumText(live.upscale.quality)}
        };
        if (!state.status.has_value())
        {
            out["status"] = nullptr;
            return out;
        }
        const services::UpscaleStatus& status = *state.status;
        // The key of a feature that is not refused stays null.
        const auto refusalWhen = [&state](bool refused, std::string UpscaleResults::* feature)
        {
            return textOrNull(refused ? refusal(state, feature) : std::nullopt);
        };

        out["active"] = upscalerActive(live, state);
        out["dlssSupported"] = status.dlssSupported;
        out["dlssUnsupportedReason"] =
            textOrNull(unsupportedReason(status.dlssSupported, state, &UpscaleSupport::superResolution));
        out["dlssRefusal"] = refusalWhen(upscalerActive(live, state), &UpscaleResults::superResolution);
        out["overVideoMemoryBudget"] = state.results.has_value() ? nlohmann::json(state.results->overVideoMemoryBudget)
                                                                 : nlohmann::json(nullptr);
        out["rayReconstruction"] = {
            {"supported", status.dlssRRSupported},
            {"unsupportedReason",
             textOrNull(unsupportedReason(status.dlssRRSupported, state, &UpscaleSupport::rayReconstruction))},
            {"requested", live.upscale.rayReconstruction},
            {"active", status.dlssRRActive},
            {"fallback", status.dlssRRFallback},
            {"refusal", refusalWhen(rayReconstructionRefused(live, status), &UpscaleResults::rayReconstruction)}
        };
        out["renderResolution"] = resolutionJson(status.renderWidth, status.renderHeight);
        out["displayResolution"] = resolutionJson(status.displayWidth, status.displayHeight);
        out["frameGen"] = {
            {"supported", status.dlssGSupported},
            {"unsupportedReason",
             textOrNull(unsupportedReason(status.dlssGSupported, state, &UpscaleSupport::frameGeneration))},
            {"requested", live.frameGen.enabled},
            {"active", status.frameGenActive},
            {"refusal", refusalWhen(services::frameGenRefused(status, live.frameGen.enabled), &UpscaleResults::frameGeneration)},
            {"numFramesToGenerate", live.frameGen.numFramesToGenerate}
        };
        out["reflex"] = {
            {"supported", status.reflexSupported},
            {"unsupportedReason", textOrNull(unsupportedReason(status.reflexSupported, state, &UpscaleSupport::reflex))},
            {"requestedMode", enumText(requestedReflexMode(live.reflex))},
            {"active", status.reflexActive},
            {"refusal", refusalWhen(reflexRefused(live, status), &UpscaleResults::reflex)},
            {"mode", enumText(status.reflexMode)},
            {"forcedByFrameGen", reflexForced(live, status)}
        };
        out["latency"] = nullptr;
        if (status.latencyValid)
        {
            out["latency"] = {
                {"gpuFrameTimeUs", measuredUs(status.gpuFrameTimeUs)},
                {"totalLatencyUs", measuredUs(status.totalLatencyUs)}
            };
        }
        return out;
    }

    std::vector<std::string> upscalerWarnings(const PostProcessSettings& live, const UpscalerState& state)
    {
        std::vector<std::string> warnings;
        if (!state.status.has_value())
        {
            return warnings;
        }
        const services::UpscaleStatus& status = *state.status;

        if (upscalerRequested(live) && !status.dlssSupported)
        {
            warnings.push_back("The upscaler is on but DLSS is not available, so it stays off: " +
                               unsupportedReason(false, state, &UpscaleSupport::superResolution)
                                   .value_or("DLSS is not supported on this GPU or driver"));
        }
        if (upscalerActive(live, state) && refusal(state, &UpscaleResults::superResolution).has_value())
        {
            warnings.push_back("DLSS is on but Streamline refuses to run it" +
                               refusalSuffix(state, &UpscaleResults::superResolution) +
                               ", so the image is only scaled up; see logs_read");
        }
        if (upscalerActive(live, state) && state.results.has_value() && state.results->overVideoMemoryBudget)
        {
            warnings.push_back("DLSS runs, but " + std::string(::postprocess::overVideoMemoryBudgetText) +
                               "; memory_get shows what uses it");
        }

        // Without DLSS the reason above covers it.
        if (live.upscale.rayReconstruction && upscalerActive(live, state))
        {
            if (!status.dlssRRSupported)
            {
                warnings.push_back("Ray Reconstruction is not available, so DLSS runs without it: " +
                                   unsupportedReason(false, state, &UpscaleSupport::rayReconstruction)
                                       .value_or(unsupportedText));
            }
            else if (rayReconstructionRefused(live, status))
            {
                warnings.push_back("Ray Reconstruction could not run" +
                                   refusalSuffix(state, &UpscaleResults::rayReconstruction) +
                                   ", so standard DLSS runs; see logs_read");
            }
        }

        if (live.frameGen.enabled && !status.dlssGSupported)
        {
            warnings.push_back("Frame Generation is not available, so it stays off: " +
                               unsupportedReason(false, state, &UpscaleSupport::frameGeneration).value_or(unsupportedText));
        }
        else if (live.frameGen.enabled && !upscalerActive(live, state))
        {
            warnings.emplace_back("postProcess.frameGen is on but stays off until DLSS runs: Frame Generation needs "
                                  "postProcess.upscale {enabled:true, mode:'DLSS'}");
        }
        else if (services::frameGenRefused(status, live.frameGen.enabled))
        {
            std::string text = "Streamline refused Frame Generation" + refusalSuffix(state, &UpscaleResults::frameGeneration);
            if (live.frameGen.numFramesToGenerate > 1)
            {
                text += "; numFramesToGenerate above 1 needs an RTX 50 series GPU";
            }
            if (!status.reflexSupported)
            {
                text += "; it needs Reflex, which is not available";
            }
            warnings.push_back(text + "; see logs_read");
        }

        if (reflexForced(live, status))
        {
            warnings.emplace_back("Reflex runs although postProcess.reflex.enabled is false: Frame Generation needs it");
        }
        if (live.reflex.enabled && !status.reflexSupported)
        {
            warnings.push_back("Reflex is not available, so it stays off: " +
                               unsupportedReason(false, state, &UpscaleSupport::reflex).value_or(unsupportedText));
        }
        else if (reflexRefused(live, status))
        {
            warnings.push_back("Streamline refused Reflex" + refusalSuffix(state, &UpscaleResults::reflex) +
                               "; see logs_read");
        }
        else if (live.reflex.enabled && live.reflex.mode == ReflexMode::Off)
        {
            warnings.emplace_back("postProcess.reflex.mode is Off but enabled is true: Reflex runs as On; set "
                                  "enabled:false to turn it off");
        }
        return warnings;
    }
}
