#pragma once

#include "RenderSettingsToolSupport.hpp"

#include "postprocess/UpscaleResults.hpp"
#include "postprocess/UpscaleSupport.hpp"
#include "providers/render/IPostProcessProvider.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

// VK-1821: effective.upscaler of render_settings_get / render_settings_set and the warnings that go with it: what of
// DLSS, Frame Generation and Reflex is requested, what Streamline accepted, why a feature is unsupported, and the result
// Streamline refused a supported one with (VK-1986). The requests come from the LIVE settings, because the engine
// derived what runs from the last applied ones.
namespace mcp::tools::env
{
    struct UpscalerState
    {
        std::optional<services::UpscaleStatus> status;        // nullopt: no handler, nothing is known
        std::optional<::postprocess::UpscaleSupport> support; // nullopt: no handler, the reasons are unknown
        std::optional<::postprocess::UpscaleResults> results; // nullopt: no handler, the refusals are unknown
    };

    // GetUpscaleStatusQuery + GetUpscaleSupportQuery + GetUpscaleResultsQuery; a missing handler is not an error. Main
    // thread.
    UpscalerState queryUpscalerState();

    // Whether DLSS runs (without a status: whether it is requested). Any thread.
    bool upscalerActive(const PostProcessSettings& live, const UpscalerState& state);

    // Without a status {requested, quality, status: null}; otherwise every key is present and null means "not
    // known". Any thread.
    nlohmann::json upscalerJson(const PostProcessSettings& live, const UpscalerState& state);

    // Why something requested does not run, or runs without being requested. Empty without a status. Any thread.
    std::vector<std::string> upscalerWarnings(const PostProcessSettings& live, const UpscalerState& state);
}
