#include "UpscaleManager.hpp"
#include "TemporalUpscaleMath.hpp"
#include "../../core/Device.hpp"
#include "../../../utilities/print/Log.hpp"
#include "../../../utilities/config/Config.hpp"
#include "../../../utilities/launch/StreamlineLog.hpp"

#include <array>
#include <exception>
#include <string_view>

#ifdef VF_STREAMLINE_ENABLED
#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_dlss_d.h>
#include <sl_reflex.h>
#include <sl_consts.h>
#include <sl_helpers_vk.h>
#include <sl_matrix_helpers.h>
#endif

namespace render::upscaling
{
#ifdef VF_STREAMLINE_ENABLED
    // Streamline matrices are row-major AND row-vector (p' = p * S), which is byte-identical to GLM's column-major,
    // column-vector memory: a straight copy, never a transpose (VK-1662; see toStreamlineMatrix). The old transpose
    // handed DLSS, Ray Reconstruction and Frame Generation transposed camera matrices.
    static sl::float4x4 toSL(const glm::mat4& m)
    {
        const std::array<float, 16> rows = toStreamlineMatrix(m);
        sl::float4x4 r;
        for (uint32_t i = 0; i < 4; ++i)
            r[i] = {rows[4 * i], rows[4 * i + 1], rows[4 * i + 2], rows[4 * i + 3]};
        return r;
    }

    static sl::DLSSMode qualityToDLSSMode(::postprocess::UpscaleQuality q)
    {
        switch (q)
        {
        case ::postprocess::UpscaleQuality::Native:           return sl::DLSSMode::eDLAA;
        case ::postprocess::UpscaleQuality::Quality:          return sl::DLSSMode::eMaxQuality;
        case ::postprocess::UpscaleQuality::Balanced:         return sl::DLSSMode::eBalanced;
        case ::postprocess::UpscaleQuality::Performance:      return sl::DLSSMode::eMaxPerformance;
        case ::postprocess::UpscaleQuality::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
        }
        return sl::DLSSMode::eMaxQuality;
    }

    // The one place that fills sl::DLSSOptions: applySettings (the full post-process apply) and
    // refreshSizeDependentOptions (VK-1808, the resize path) both send what this builds.
    static sl::DLSSOptions makeDLSSOptions(const DLSSRequest& request)
    {
        sl::DLSSOptions dlssOptions{};
        dlssOptions.mode = qualityToDLSSMode(request.quality);
        dlssOptions.outputWidth = request.outputWidth;
        dlssOptions.outputHeight = request.outputHeight;
        dlssOptions.colorBuffersHDR = sl::Boolean::eTrue;
        // VK-1663: DLSS-SR uses the engine's exposure, not its own. evaluate() tags a 1x1 kBufferTypeExposure
        // texel every frame holding the LINEAR multiplier the tonemapper applies this frame (DLSS SR guide §3.9:
        // "typically the same value provided to the renderer's tonemapper"), so DLSS history follows the engine's
        // eye adaptation and manual exposure. Streamline 2.11.1 and 2.14.16 (re-checked for VK-1831) read this flag
        // only when they create the NGX feature (sl.dlss dlssEntry.cpp: its recreate check compares mode, output size
        // and presets only) and force auto exposure if the exposure tag is missing on that frame, so keep it a
        // constant: a runtime toggle would silently wait for the next mode / size / preset change. Re-sending
        // identical options (every full post-process apply does; the Weather service no longer applies them per
        // frame, VK-1804) is a plain
        // store. preExposure and exposureScale keep their 1.0 defaults: the colour input is not pre-exposed (the
        // tonemapper applies the exposure after the upscaler). VK-1808: a new output size, sent by the resize
        // path, is what makes Streamline recreate the feature for the new display size.
        dlssOptions.useAutoExposure = sl::Boolean::eFalse;

        // Force transformer-based (DLTSS) presets for all quality modes.
        // Without this, Blackwell GPUs auto-select DLUnified (encoder/decoder)
        // for Performance/UltraPerf which requires denoiser inputs we don't provide.
        // VK-1663: presets J and K are also the only ones that read the exposure texel (DLSS SR guide §3.9;
        // preset L always auto-exposes), so keep K while useAutoExposure is eFalse.
        dlssOptions.dlaaPreset = sl::DLSSPreset::ePresetK;
        dlssOptions.qualityPreset = sl::DLSSPreset::ePresetK;
        dlssOptions.balancedPreset = sl::DLSSPreset::ePresetK;
        dlssOptions.performancePreset = sl::DLSSPreset::ePresetK;
        dlssOptions.ultraPerformancePreset = sl::DLSSPreset::ePresetK;
        return dlssOptions;
    }

    // The one place that fills sl::DLSSGOptions (applyFrameGenSettings and refreshSizeDependentOptions).
    // The flags, formats, dynamic-resolution sizes and queue mode keep their Streamline defaults, as before.
    static sl::DLSSGOptions makeDLSSGOptions(const DLSSGRequest& request)
    {
        sl::DLSSGOptions options{};
        options.mode = request.enabled ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        options.numFramesToGenerate = request.numFramesToGenerate;
        options.numBackBuffers = request.numBackBuffers;
        options.colorWidth = request.colorWidth;
        options.colorHeight = request.colorHeight;
        options.mvecDepthWidth = request.mvecDepthWidth;
        options.mvecDepthHeight = request.mvecDepthHeight;
        return options;
    }

    static const char* slResultToString(sl::Result r)
    {
        switch (r)
        {
        case sl::Result::eOk: return "Ok";
        case sl::Result::eErrorIO: return "ErrorIO";
        case sl::Result::eErrorDriverOutOfDate: return "ErrorDriverOutOfDate";
        case sl::Result::eErrorOSOutOfDate: return "ErrorOSOutOfDate";
        case sl::Result::eErrorOSDisabledHWS: return "ErrorOSDisabledHWS";
        case sl::Result::eErrorDeviceNotCreated: return "ErrorDeviceNotCreated";
        case sl::Result::eErrorNoSupportedAdapterFound: return "ErrorNoSupportedAdapterFound";
        case sl::Result::eErrorAdapterNotSupported: return "ErrorAdapterNotSupported";
        case sl::Result::eErrorNoPlugins: return "ErrorNoPlugins";
        case sl::Result::eErrorVulkanAPI: return "ErrorVulkanAPI";
        case sl::Result::eErrorDXGIAPI: return "ErrorDXGIAPI";
        case sl::Result::eErrorD3DAPI: return "ErrorD3DAPI";
        case sl::Result::eErrorNRDAPI: return "ErrorNRDAPI";
        case sl::Result::eErrorNVAPI: return "ErrorNVAPI";
        case sl::Result::eErrorReflexAPI: return "ErrorReflexAPI";
        case sl::Result::eErrorNGXFailed: return "ErrorNGXFailed";
        case sl::Result::eErrorJSONParsing: return "ErrorJSONParsing";
        case sl::Result::eErrorMissingProxy: return "ErrorMissingProxy";
        case sl::Result::eErrorMissingResourceState: return "ErrorMissingResourceState";
        case sl::Result::eErrorInvalidIntegration: return "ErrorInvalidIntegration";
        case sl::Result::eErrorMissingInputParameter: return "ErrorMissingInputParameter";
        case sl::Result::eErrorNotInitialized: return "ErrorNotInitialized";
        case sl::Result::eErrorComputeFailed: return "ErrorComputeFailed";
        case sl::Result::eErrorInitNotCalled: return "ErrorInitNotCalled";
        case sl::Result::eErrorExceptionHandler: return "ErrorExceptionHandler";
        case sl::Result::eErrorInvalidParameter: return "ErrorInvalidParameter";
        case sl::Result::eErrorMissingConstants: return "ErrorMissingConstants";
        case sl::Result::eErrorDuplicatedConstants: return "ErrorDuplicatedConstants";
        case sl::Result::eErrorMissingOrInvalidAPI: return "ErrorMissingOrInvalidAPI";
        case sl::Result::eErrorCommonConstantsMissing: return "ErrorCommonConstantsMissing";
        case sl::Result::eErrorUnsupportedInterface: return "ErrorUnsupportedInterface";
        case sl::Result::eErrorFeatureMissing: return "ErrorFeatureMissing";
        case sl::Result::eErrorFeatureNotSupported: return "ErrorFeatureNotSupported";
        case sl::Result::eErrorFeatureMissingHooks: return "ErrorFeatureMissingHooks";
        case sl::Result::eErrorFeatureFailedToLoad: return "ErrorFeatureFailedToLoad";
        case sl::Result::eErrorFeatureWrongPriority: return "ErrorFeatureWrongPriority";
        case sl::Result::eErrorFeatureMissingDependency: return "ErrorFeatureMissingDependency";
        case sl::Result::eErrorFeatureManagerInvalidState: return "ErrorFeatureManagerInvalidState";
        case sl::Result::eErrorInvalidState: return "ErrorInvalidState";
        case sl::Result::eWarnOutOfVRAM: return "WarnOutOfVRAM";
        default: return "Unknown";
        }
    }

    // eWarnOutOfVRAM is no refusal (VK-1986): Streamline returns it in place of eOk when the work is done but the
    // process holds more video memory than its budget (2.14.16, sl.common's slEvaluateFeatureInternal). Every answer to
    // a request goes through here.
    static bool slAccepted(sl::Result result) noexcept
    {
        return result == sl::Result::eOk || result == sl::Result::eWarnOutOfVRAM;
    }

    // What UpscaleManager's result members hold: 0 while nothing stopped the feature.
    static_assert(static_cast<int>(sl::Result::eOk) == 0);
    static int refusalOf(sl::Result result) noexcept
    {
        return slAccepted(result) ? 0 : static_cast<int>(result);
    }

    // VK-1821: the cause a slIsFeatureSupported answer proves. eErrorFeatureNotSupported stays Other on purpose:
    // Ray Reconstruction returns it for a missing application identity too (see initStreamline), so it does not
    // prove a GPU limit.
    static ::postprocess::UpscaleUnsupportedReason unsupportedReasonOf(sl::Result r)
    {
        using Reason = ::postprocess::UpscaleUnsupportedReason;
        switch (r)
        {
        case sl::Result::eOk: return Reason::None;
        case sl::Result::eErrorOSDisabledHWS: return Reason::HardwareSchedulingOff;
        case sl::Result::eErrorDriverOutOfDate: return Reason::DriverOutOfDate;
        case sl::Result::eErrorOSOutOfDate: return Reason::OSOutOfDate;
        case sl::Result::eErrorNoSupportedAdapterFound:
        case sl::Result::eErrorAdapterNotSupported: return Reason::AdapterNotSupported;
        case sl::Result::eErrorNoPlugins:
        case sl::Result::eErrorFeatureMissing:
        case sl::Result::eErrorFeatureFailedToLoad:
        case sl::Result::eErrorFeatureMissingDependency: return Reason::NotLoaded;
        default: return Reason::Other;
        }
    }

    static sl::LogLevel toStreamlineLogLevel(launch::StreamlineLogLevel level)
    {
        switch (level)
        {
        case launch::StreamlineLogLevel::Default: return sl::LogLevel::eDefault;
        case launch::StreamlineLogLevel::Verbose: return sl::LogLevel::eVerbose;
        case launch::StreamlineLogLevel::Off:     break;
        }
        return sl::LogLevel::eOff;
    }

    // VK-1819: every line Streamline logs, sent to the engine log. Runs on Streamline's own log thread, which
    // slShutdown stops, so no line comes after it. The text already starts with the time and "[streamline]" and
    // ends with a line break.
    static void onStreamlineLog(sl::LogType type, const char* message) noexcept
    {
        if (message == nullptr) return;

        std::string_view text(message);
        while (text.ends_with('\n') || text.ends_with('\r'))
            text.remove_suffix(1);
        if (text.empty()) return;

        launch::countStreamlineLogMessage();
        try
        {
            if (type == sl::LogType::eError)
                vfLogError("{}", text);
            else if (type == sl::LogType::eWarn)
                vfLogWarning("{}", text);
            else
                vfLogInfo("{}", text);
        }
        catch (const std::exception&)
        {
            // Streamline's log thread must not die of a line that could not be formatted.
        }
    }
#endif

    UpscaleManager::~UpscaleManager()
    {
        shutdown();
    }

    bool UpscaleManager::initStreamline()
    {
#ifdef VF_STREAMLINE_ENABLED
        if (streamlineInitialized) return streamlineAvailable;

        sl::Feature featuresToLoad[] = {
            sl::kFeatureDLSS,
            sl::kFeatureDLSS_G,
            // DLSS-D (Ray Reconstruction) — AI denoiser for ray-traced effects (VK-1245).
            sl::kFeatureDLSS_RR,
            sl::kFeatureReflex,
            // PCL provides slPCLSetMarker; without it every latency marker fails to resolve.
            sl::kFeaturePCL
        };

        sl::Preferences prefs{};
        prefs.showConsole = false;
        // VK-1819: --streamline-log, off by default. The callback is set also when it is off: Streamline's own
        // overrides (SL_LOG_LEVEL, the registry, sl.interposer.json) are applied after these preferences and can
        // turn the log on, and then its lines reach the engine log too.
        prefs.logLevel = toStreamlineLogLevel(launch::streamlineLogLevel());
        prefs.logMessageCallback = &onStreamlineLog;
        prefs.featuresToLoad = featuresToLoad;
        prefs.numFeaturesToLoad = static_cast<uint32_t>(std::size(featuresToLoad));
        prefs.engine = sl::EngineType::eCustom;
        // The repo-root VERSION (VK-1680); ::Version because Streamline declares sl::Version.
        prefs.engineVersion = ::Version::text;
        // NGX requires application identity. We have no NVIDIA-issued applicationId, so we
        // supply a stable projectId GUID + engine + engineVersion instead (the supported path
        // for custom engines — see sl::Preferences::projectId). DLSS SR / Frame Gen tolerate a
        // missing identity, but DLSS-D (Ray Reconstruction) does NOT fall back and reports
        // ErrorFeatureNotSupported without it (VK-1245).
        prefs.projectId = "f8bb46ef-d68c-4dad-9705-f637a60da285";
        prefs.renderAPI = sl::RenderAPI::eVulkan;
        // Vulkan calls are routed through sl.interposer.dll's vkGetInstanceProcAddr
        // (set up in Device::createInstance), so Streamline automatically tracks
        // vkCreateInstance/vkCreateDevice and all resource creation.
        // eUseFrameBasedResourceTagging is required for slSetTagForFrame().
        prefs.flags = sl::PreferenceFlags::eUseFrameBasedResourceTagging;

        sl::Result result = slInit(prefs);
        streamlineInitialized = true;

        if (result == sl::Result::eOk)
        {
            streamlineAvailable = true;
            vfLogInfo("Streamline SDK initialized successfully");
        }
        else
        {
            streamlineAvailable = false;
            vfLogWarning("Streamline SDK init failed: {} ({}). "
                         "Upscaling features will not be available.",
                         slResultToString(result), static_cast<int>(result));
        }

        return streamlineAvailable;
#else
        vfLogInfo("Streamline SDK not enabled (VF_STREAMLINE_ENABLED not defined)");
        return false;
#endif
    }

    std::vector<const char*> UpscaleManager::getRequiredInstanceExtensions()
    {
        std::vector<const char*> extensions;
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return extensions;

        sl::FeatureRequirements reqs{};
        sl::Result result = slGetFeatureRequirements(sl::kFeatureDLSS, reqs);
        if (result == sl::Result::eOk && reqs.vkNumInstanceExtensions > 0)
        {
            for (uint32_t i = 0; i < reqs.vkNumInstanceExtensions; ++i)
                extensions.push_back(reqs.vkInstanceExtensions[i]);
            vfLogInfo("Streamline requires {} instance extensions", reqs.vkNumInstanceExtensions);
        }
#endif
        return extensions;
    }

    std::vector<const char*> UpscaleManager::getRequiredDeviceExtensions()
    {
        std::vector<const char*> extensions;
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return extensions;

        sl::FeatureRequirements reqs{};
        sl::Result result = slGetFeatureRequirements(sl::kFeatureDLSS, reqs);
        if (result == sl::Result::eOk && reqs.vkNumDeviceExtensions > 0)
        {
            for (uint32_t i = 0; i < reqs.vkNumDeviceExtensions; ++i)
                extensions.push_back(reqs.vkDeviceExtensions[i]);
            vfLogInfo("Streamline requires {} device extensions", reqs.vkNumDeviceExtensions);
        }
#endif
        return extensions;
    }

    bool UpscaleManager::setVulkanDevice(core::Device& device)
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return false;

        // Vulkan calls go through sl.interposer.dll's proxy vkGetInstanceProcAddr,
        // so Streamline already tracks the VkInstance, VkDevice, and all resources.
        // No slSetVulkanInfo needed — the interposer handles it automatically.
        vfLogInfo("Streamline: Vulkan device set via interposer tracking");

        deviceSet = true;
        instance = this;
        validationWrapsHandles = device.validationWrapsHandles();
        queryFeatureSupport();
        // VK-1830: Streamline wants slReflexSetOptions called at least once before the first slReflexSleep, also
        // with Reflex Off. Off goes out here, before the render thread starts; the scene's identical Off later is
        // skipped by the gate.
        applyReflexSettings({});

        vfLogInfo("Streamline Vulkan device set. DLSS={}",
                  dlssSupported ? "supported" : "not supported");
        return true;
#else
        return false;
#endif
    }

    void UpscaleManager::shutdown()
    {
#ifdef VF_STREAMLINE_ENABLED
        if (streamlineInitialized && streamlineAvailable)
        {
            // Free DLSS resources before shutdown to avoid leaked Vulkan objects
            if (deviceSet)
            {
                slFreeResources(sl::kFeatureDLSS_G, sl::ViewportHandle{0});
                slFreeResources(sl::kFeatureDLSS, sl::ViewportHandle{0});
                if (dlssRRSupported)
                    slFreeResources(sl::kFeatureDLSS_RR, sl::ViewportHandle{0});
            }
            // VK-1830: switches an accepted On back to Off; an accepted Off is skipped by the gate.
            if (reflexOptionsAccepted)
                applyReflexSettings({});
            slShutdown();
            streamlineAvailable = false;
            streamlineInitialized = false;
            deviceSet = false;
            reflexOptionsAccepted = false;
            pclStatsWindowMessage = 0;
            instance = nullptr;
            vfLogInfo("Streamline SDK shut down");
        }
#endif
    }

    void UpscaleManager::queryFeatureSupport()
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!deviceSet) return;

        sl::AdapterInfo adapterInfo{};

        sl::Result dlssResult = slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo);
        dlssSupported = (dlssResult == sl::Result::eOk);
        vfLogInfo("Streamline DLSS support query: {} ({})",
                  slResultToString(dlssResult), static_cast<int>(dlssResult));

        sl::Result dlssGResult = slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);
        dlssGSupported = (dlssGResult == sl::Result::eOk);
        vfLogInfo("Streamline DLSS-G (Frame Gen) support query: {} ({})",
                  slResultToString(dlssGResult), static_cast<int>(dlssGResult));

        sl::Result reflexResult = slIsFeatureSupported(sl::kFeatureReflex, adapterInfo);
        reflexSupported = (reflexResult == sl::Result::eOk);
        vfLogInfo("Streamline Reflex support query: {} ({})",
                  slResultToString(reflexResult), static_cast<int>(reflexResult));

        // VK-1830: the latency markers (slPCLSetMarker) belong to the PCL feature and are sent every frame
        // while it is supported, whatever the Reflex mode.
        sl::Result pclResult = slIsFeatureSupported(sl::kFeaturePCL, adapterInfo);
        pclSupported = (pclResult == sl::Result::eOk);
        vfLogInfo("Streamline PCL (latency markers) support query: {} ({})",
                  slResultToString(pclResult), static_cast<int>(pclResult));

        // VK-1827: Reflex (and DLSS-G, which needs Reflex and paces frames through the same low-latency path)
        // reached the driver below the validation layer in Streamline 2.11 (NvLowLatencyVk -> NVAPI). With the layer's
        // handle wrapping still on, the driver dereferences the layer's wrapped handles and crashes on the first Reflex
        // sleep. Streamline 2.14 tries VK_NV_low_latency2 first, which goes through the Vulkan dispatch chain (and so
        // through the layer), but NvLowLatencyVk remains its fallback and DLSS-G is closed source, so the guard stays
        // (VK-1831). core::Device turns the wrapping off; when it could not, both features stay off, and so do the
        // latency markers (VK-1830), so nothing reaches NVIDIA's low-latency path through wrapped handles.
        if (validationWrapsHandles && (reflexSupported || dlssGSupported))
        {
            reflexSupported = false;
            dlssGSupported = false;
            pclSupported = false;
            vfLogError("Streamline: Reflex, its latency markers and DLSS Frame Generation are disabled because the "
                       "Vulkan validation layer still wraps handles, which NVIDIA's low-latency driver path cannot "
                       "use (VK-1827)");
        }

        // VK-1840: the PC latency ping belongs to Streamline's PCL stats: while an ETW consumer enables PCL, sl.pcl's
        // ping thread posts this registered message to our foreground window (or to PCLOptions::idThread, which the
        // engine never sets), and MainLoop answers with PCLMarker::ePCLatencyPing on the frame whose simulation
        // consumes it. The ping never reaches the driver; a ping sent every frame only skewed the PCL ETW stream.
        // The engine never calls slPCLSetOptions: sl.reflex copies ReflexOptions::idThread / virtualKey into the PCL
        // options on every slReflexSetOptions. PCLState's constructor leaves statsWindowMessage unset, so it is read
        // only when the call succeeded. Reset first, so a re-query cannot keep a stale id.
        pclStatsWindowMessage = 0;
        if (pclSupported)
        {
            sl::PCLState pclState{};
            const sl::Result stateResult = slPCLGetState(pclState);
            if (stateResult == sl::Result::eOk)
                pclStatsWindowMessage = pclState.statsWindowMessage;
            vfLogInfo("Streamline PCL stats ping message: 0x{:x} (state query: {} ({}))",
                      pclStatsWindowMessage, slResultToString(stateResult), static_cast<int>(stateResult));
        }

        // DLSS-D (Ray Reconstruction). Unlike DLSS SR / Frame Gen this does NOT fall back when
        // NGX lacks a valid application identity — the projectId set in initStreamline() is what
        // lets this return eOk. This query is the VK-1245 Phase 0 GO/NO-GO gate (VK-1245).
        sl::Result dlssRRResult = slIsFeatureSupported(sl::kFeatureDLSS_RR, adapterInfo);
        dlssRRSupported = (dlssRRResult == sl::Result::eOk);
        vfLogInfo("Streamline DLSS-D (Ray Reconstruction) support query: {} ({})",
                  slResultToString(dlssRRResult), static_cast<int>(dlssRRResult));
        if (dlssRRSupported)
        {
            bool rrLoaded = false;
            sl::Result rrLoadResult = slIsFeatureLoaded(sl::kFeatureDLSS_RR, rrLoaded);
            vfLogInfo("Streamline DLSS-D loaded: {} (query result: {})",
                      rrLoaded ? "yes" : "no", slResultToString(rrLoadResult));
        }

        // Check if DLSS feature actually loaded
        if (dlssSupported)
        {
            bool loaded = false;
            sl::Result loadResult = slIsFeatureLoaded(sl::kFeatureDLSS, loaded);
            vfLogInfo("Streamline DLSS loaded: {} (query result: {})",
                      loaded ? "yes" : "no", slResultToString(loadResult));
        }

        // Check feature requirements for more details
        sl::FeatureRequirements reqs{};
        sl::Result reqResult = slGetFeatureRequirements(sl::kFeatureDLSS, reqs);
        if (reqResult == sl::Result::eOk)
        {
            vfLogInfo("Streamline DLSS requirements: flags=0x{:x}, computeQueues={}, graphicsQueues={}, vkExtensions={}",
                      static_cast<uint32_t>(reqs.flags),
                      reqs.vkNumComputeQueuesRequired,
                      reqs.vkNumGraphicsQueuesRequired,
                      reqs.vkNumDeviceExtensions);
            vfLogInfo("Streamline DLSS OS: detected={}.{}.{}, required={}.{}.{}",
                      reqs.osVersionDetected.major, reqs.osVersionDetected.minor, reqs.osVersionDetected.build,
                      reqs.osVersionRequired.major, reqs.osVersionRequired.minor, reqs.osVersionRequired.build);
            vfLogInfo("Streamline DLSS driver: detected={}.{}.{}, required={}.{}.{}",
                      reqs.driverVersionDetected.major, reqs.driverVersionDetected.minor, reqs.driverVersionDetected.build,
                      reqs.driverVersionRequired.major, reqs.driverVersionRequired.minor, reqs.driverVersionRequired.build);

            bool vulkanSupported = (static_cast<uint32_t>(reqs.flags) &
                                    static_cast<uint32_t>(sl::FeatureRequirementFlags::eVulkanSupported)) != 0;
            vfLogInfo("Streamline DLSS Vulkan supported flag: {}", vulkanSupported ? "yes" : "no");
        }
        else
        {
            vfLogWarning("Streamline DLSS requirements query failed: {} ({})",
                         slResultToString(reqResult), static_cast<int>(reqResult));
        }

        // VK-1821: after the VK-1827 guard, so a feature it switched off is reported with that reason.
        featureSupport.superResolution = ::postprocess::upscaleFeatureSupport(
            dlssSupported, unsupportedReasonOf(dlssResult), slResultToString(dlssResult));
        featureSupport.frameGeneration = ::postprocess::upscaleFeatureSupport(
            dlssGSupported, unsupportedReasonOf(dlssGResult), slResultToString(dlssGResult));
        featureSupport.reflex = ::postprocess::upscaleFeatureSupport(
            reflexSupported, unsupportedReasonOf(reflexResult), slResultToString(reflexResult));
        featureSupport.rayReconstruction = ::postprocess::upscaleFeatureSupport(
            dlssRRSupported, unsupportedReasonOf(dlssRRResult), slResultToString(dlssRRResult));
#endif
    }

    ::postprocess::UpscaleMode UpscaleManager::resolveActiveMode(::postprocess::UpscaleMode requested) const
    {
        if (requested == ::postprocess::UpscaleMode::Off)
            return ::postprocess::UpscaleMode::Off;

        // DLSS and Auto both resolve to DLSS when supported
        if (requested == ::postprocess::UpscaleMode::DLSS ||
            requested == ::postprocess::UpscaleMode::Auto)
            return dlssSupported ? ::postprocess::UpscaleMode::DLSS : ::postprocess::UpscaleMode::Off;

        return ::postprocess::UpscaleMode::Off;
    }

    void UpscaleManager::applySettings(const ::postprocess::UpscaleSettings& settings,
                                        uint32_t outputWidth, uint32_t outputHeight)
    {
        activeMode = settings.enabled
            ? resolveActiveMode(settings.mode)
            : ::postprocess::UpscaleMode::Off;

        activeQuality = settings.quality;

        // Ray Reconstruction replaces the standard DLSS upscaler when the user enables it and
        // the GPU/driver support it. The DLSS-D options themselves are issued per-frame in
        // evaluate() (camera matrices change every frame). (VK-1245)
        dlssRRActive = (activeMode == ::postprocess::UpscaleMode::DLSS)
                    && dlssRRSupported
                    && settings.rayReconstruction;
        forceTraditionalDenoiser = settings.forceTraditionalDenoiser;
        // Re-arm RR on any settings change so toggling it off/on retries after a runtime failure.
        rayReconstructionRefusal = 0;
        superResolutionRefusal = 0;
        overVideoMemoryBudget = false;
        dlssRRActiveLogged = false;

        resolutionManager.setDisplayResolution(outputWidth, outputHeight);

        if (activeMode != ::postprocess::UpscaleMode::Off)
            resolutionManager.setQualityMode(settings.quality);
        else
            resolutionManager.setQualityMode(::postprocess::UpscaleQuality::Native);

#ifdef VF_STREAMLINE_ENABLED
        if (!deviceSet || activeMode == ::postprocess::UpscaleMode::Off) return;

        // Standard DLSS Super Resolution options. Always configured (even when RR is active) so
        // evaluate() can fall back to plain DLSS if Ray Reconstruction can't run this frame. RR
        // additionally configures its own DLSS-D options per-frame in evaluate(). (VK-1245)
        if (activeMode == ::postprocess::UpscaleMode::DLSS)
        {
            // Always sent, even when Streamline already holds these options: the state-change branch of the
            // full post-process apply re-sends on purpose after a recreate. The outcome is recorded so the
            // resize path (refreshSizeDependentOptions, VK-1808) compares against what Streamline holds.
            DLSSRequest request{};
            request.quality = settings.quality;
            request.outputWidth = outputWidth;
            request.outputHeight = outputHeight;

            const sl::Result result = slDLSSSetOptions(sl::ViewportHandle{0}, makeDLSSOptions(request));
            const bool ok = slAccepted(result);
            if (dlssRequestGate.record(request, ok) && !ok)
            {
                vfLogWarning("DLSS: options for {}x{} refused ({})",
                             outputWidth, outputHeight, slResultToString(result));
            }
        }
#endif
    }

    bool UpscaleManager::refreshSizeDependentOptions(uint32_t backBufferCount)
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!deviceSet || activeMode != ::postprocess::UpscaleMode::DLSS) return false;

        // The sizes evaluate() tags with, so the options always agree with the tagged resources.
        const vk::Extent2D display = resolutionManager.getDisplayResolution();
        const vk::Extent2D render = resolutionManager.getRenderResolution();
        if (display.width == 0 || display.height == 0) return false;

        bool outputResized = false;

        DLSSRequest dlssRequest{};
        dlssRequest.quality = activeQuality;
        dlssRequest.outputWidth = display.width;
        dlssRequest.outputHeight = display.height;
        if (dlssRequestGate.shouldSend(dlssRequest))
        {
            const sl::Result result = slDLSSSetOptions(sl::ViewportHandle{0}, makeDLSSOptions(dlssRequest));
            const bool ok = slAccepted(result);
            if (dlssRequestGate.record(dlssRequest, ok))
            {
                if (ok)
                    vfLogDebug("DLSS: output size {}x{}", display.width, display.height);
                else
                    vfLogWarning("DLSS: output size {}x{} refused ({})",
                                 display.width, display.height, slResultToString(result));
            }
            outputResized = ok;
        }

        // Frame Generation is switched on and off only by the full apply; this only follows the sizes.
        if (frameGenActive)
        {
            const DLSSGRequest dlssGRequest = dlssGRequestFor(appliedFrameGenSettings, backBufferCount,
                                                              display.width, display.height,
                                                              render.width, render.height);
            if (dlssGRequestGate.shouldSend(dlssGRequest))
            {
                const sl::Result result = slDLSSGSetOptions(sl::ViewportHandle{0}, makeDLSSGOptions(dlssGRequest));
                const bool ok = slAccepted(result);
                if (dlssGRequestGate.record(dlssGRequest, ok))
                {
                    if (ok)
                        vfLogDebug("DLSS Frame Generation: colour {}x{}, depth/motion vectors {}x{}, {} back buffers",
                                   display.width, display.height, render.width, render.height, backBufferCount);
                    else
                        vfLogWarning("DLSS Frame Generation: options for colour {}x{}, depth/motion vectors {}x{} "
                                     "refused ({})",
                                     display.width, display.height, render.width, render.height,
                                     slResultToString(result));
                }
            }
        }

        return outputResized;
#else
        (void)backBufferCount;
        return false;
#endif
    }

    bool UpscaleManager::evaluate(vk::CommandBuffer cmd, uint32_t frameIndex,
                                   const UpscaleInputs& inputs)
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!deviceSet || activeMode == ::postprocess::UpscaleMode::Off) return false;

        // Ray Reconstruction (DLSS-D) replaces standard DLSS when active. After Streamline
        // refused it once (rayReconstructionRefusal) we fall back to standard DLSS. (VK-1245)
        const bool useRR = dlssRRSupported && isDLSSRRActive();
        sl::Feature feature = useRR ? sl::kFeatureDLSS_RR : sl::kFeatureDLSS;

        sl::ViewportHandle viewport{0};

        // Reuse the shared per-frame Reflex token (minted on the main thread, re-fetched
        // here by the published index) so DLSS constants/tags align with the Reflex frame
        // and we don't double-mint tokens that trigger "Setting constants multiple times".
        sl::FrameToken* frameToken =
            static_cast<sl::FrameToken*>(acquireFrameToken(lastKickedFrameIndex.load(std::memory_order_acquire)));
        if (!frameToken) return false;

        // Set constants. Matrices go through toSL (Streamline's row-vector, row-major layout = GLM's memory).
        sl::Constants constants{};
        constants.jitterOffset = {inputs.jitterOffset.x, inputs.jitterOffset.y};
        // VK-1662: MotionVectorPass stores the vectors DLSS-native (previous - current, NDC, +y down), so 0.5 only
        // converts NDC to UV; Streamline multiplies by the render size to get the render pixels DLSS expects.
        constants.mvecScale = {0.5f, 0.5f};
        constants.reset = inputs.resetAccumulation ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        constants.depthInverted = sl::Boolean::eFalse; // Standard Z (near=0, far=1)
        constants.cameraPinholeOffset = {0.0f, 0.0f};

        // Camera matrices WITHOUT jitter (sl_consts.h: "must NOT contain temporal AA jitter offset")
        constants.cameraViewToClip = toSL(inputs.unjitteredProjection);
        constants.clipToCameraView = toSL(glm::inverse(inputs.unjitteredProjection));

        // Reprojection between the current and previous clip spaces, camera-relative in double
        // (clipToPrevClip = clipToView * viewToViewPrev * viewToClipPrev in Streamline's row-vector order).
        constants.clipToPrevClip = toSL(reprojectionMatrix(inputs.prevUnjitteredProjection, inputs.prevViewMatrix,
                                                           inputs.viewMatrix, inputs.unjitteredProjection));
        constants.prevClipToClip = toSL(reprojectionMatrix(inputs.unjitteredProjection, inputs.viewMatrix,
                                                           inputs.prevViewMatrix, inputs.prevUnjitteredProjection));

        // Camera vectors from view matrix (inverse view = camera-to-world)
        glm::mat4 invView = glm::inverse(inputs.viewMatrix);
        constants.cameraPos = {invView[3][0], invView[3][1], invView[3][2]};
        constants.cameraRight = {invView[0][0], invView[0][1], invView[0][2]};
        constants.cameraUp = {invView[1][0], invView[1][1], invView[1][2]};
        // VK-1662: forward = the look direction. The engine's views are right-handed (cameras look down -Z), so it
        // is -Z of camera-to-world, as RTX Remix sends for right-handed matrices; +Z was the backward vector.
        constants.cameraFwd = {-invView[2][0], -invView[2][1], -invView[2][2]};

        constants.cameraNear = inputs.nearPlane;
        constants.cameraFar = inputs.farPlane;
        float aspectRatio = static_cast<float>(inputs.renderExtent.width)
                          / static_cast<float>(inputs.renderExtent.height);
        constants.cameraAspectRatio = aspectRatio;
        constants.cameraFOV = verticalFov(inputs.unjitteredProjection); // |[1][1]|: the projections are Y-flipped

        constants.cameraMotionIncluded = sl::Boolean::eTrue;
        constants.motionVectors3D = sl::Boolean::eFalse;
        constants.motionVectorsInvalidValue = 0.0f;
        constants.orthographicProjection = isOrthographic(inputs.unjitteredProjection)
                                         ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        constants.motionVectorsDilated = sl::Boolean::eFalse;
        // VK-1662: both ends of every vector are re-projected with unjittered projections (MotionVectorPass), so
        // DLSS must not subtract any jitter from them.
        constants.motionVectorsJittered = sl::Boolean::eFalse;

        slSetConstants(constants, *frameToken, viewport);

        // Ray Reconstruction options are issued per-frame because the world<->view matrices it
        // needs to reproject world-space normals change every frame. normalRoughnessMode=ePacked
        // matches the depth-prepass normal target (roughness in .w). (VK-1245)
        if (useRR)
        {
            sl::DLSSDOptions rrOptions{};
            rrOptions.mode = qualityToDLSSMode(activeQuality);
            rrOptions.outputWidth = inputs.displayExtent.width;
            rrOptions.outputHeight = inputs.displayExtent.height;
            rrOptions.colorBuffersHDR = sl::Boolean::eTrue;
            rrOptions.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::ePacked;
            rrOptions.worldToCameraView = toSL(inputs.viewMatrix);
            rrOptions.cameraViewToWorld = toSL(glm::inverse(inputs.viewMatrix));
            slDLSSDSetOptions(viewport, rrOptions);
        }

        // Tag resources. RR adds normal-roughness + (optional) albedo / hit-distance guides on
        // top of the standard upscaler tags, so size for the larger set.
        sl::ResourceTag tags[12]{};
        uint32_t tagCount = 0;

        sl::Resource colorRes{sl::ResourceType::eTex2d, inputs.colorInput,
                              nullptr, static_cast<VkImageView>(inputs.colorView),
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        colorRes.width = inputs.renderExtent.width;
        colorRes.height = inputs.renderExtent.height;
        colorRes.nativeFormat = static_cast<uint32_t>(inputs.colorFormat);
        colorRes.mipLevels = 1;
        colorRes.arrayLayers = 1;
        tags[tagCount++] = sl::ResourceTag{&colorRes, sl::kBufferTypeScalingInputColor,
                                            sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};

        // HUDLessColor — same as color input since UI is composited after upscaling.
        // Standard DLSS only; Ray Reconstruction does not consume a HUD-less tag.
        if (!useRR)
        {
            tags[tagCount++] = sl::ResourceTag{&colorRes, sl::kBufferTypeHUDLessColor,
                                                sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};
        }

        sl::Resource depthRes{sl::ResourceType::eTex2d, inputs.depthInput,
                              nullptr, static_cast<VkImageView>(inputs.depthView),
                              VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        depthRes.width = inputs.renderExtent.width;
        depthRes.height = inputs.renderExtent.height;
        depthRes.nativeFormat = static_cast<uint32_t>(inputs.depthFormat);
        depthRes.mipLevels = 1;
        depthRes.arrayLayers = 1;
        tags[tagCount++] = sl::ResourceTag{&depthRes, sl::kBufferTypeDepth,
                                            sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};

        sl::Resource mvecRes{sl::ResourceType::eTex2d, inputs.motionVectors,
                             nullptr, static_cast<VkImageView>(inputs.motionView),
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        mvecRes.width = inputs.renderExtent.width;
        mvecRes.height = inputs.renderExtent.height;
        mvecRes.nativeFormat = static_cast<uint32_t>(inputs.motionFormat);
        mvecRes.mipLevels = 1;
        mvecRes.arrayLayers = 1;
        tags[tagCount++] = sl::ResourceTag{&mvecRes, sl::kBufferTypeMotionVectors,
                                            sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};

        sl::Resource outputRes{sl::ResourceType::eTex2d, inputs.output,
                               nullptr, static_cast<VkImageView>(inputs.outputView),
                               VK_IMAGE_LAYOUT_GENERAL};
        outputRes.width = inputs.displayExtent.width;
        outputRes.height = inputs.displayExtent.height;
        outputRes.nativeFormat = static_cast<uint32_t>(inputs.outputFormat);
        outputRes.mipLevels = 1;
        outputRes.arrayLayers = 1;
        tags[tagCount++] = sl::ResourceTag{&outputRes, sl::kBufferTypeScalingOutputColor,
                                            sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};

        if (inputs.reactiveMask)
        {
            sl::Resource reactiveRes{sl::ResourceType::eTex2d, inputs.reactiveMask,
                                     nullptr, static_cast<VkImageView>(inputs.reactiveView),
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            reactiveRes.width = inputs.renderExtent.width;
            reactiveRes.height = inputs.renderExtent.height;
            reactiveRes.nativeFormat = static_cast<uint32_t>(inputs.reactiveFormat);
            reactiveRes.mipLevels = 1;
            reactiveRes.arrayLayers = 1;
            tags[tagCount++] = sl::ResourceTag{&reactiveRes, sl::kBufferTypeTransparencyHint,
                                                sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};
        }

        sl::Resource exposureRes{};
        if (inputs.exposureImage)
        {
            exposureRes = sl::Resource{sl::ResourceType::eTex2d, inputs.exposureImage,
                                       nullptr, static_cast<VkImageView>(inputs.exposureView),
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            exposureRes.width = 1;
            exposureRes.height = 1;
            exposureRes.nativeFormat = VK_FORMAT_R32_SFLOAT;
            exposureRes.mipLevels = 1;
            exposureRes.arrayLayers = 1;
            tags[tagCount++] = sl::ResourceTag{&exposureRes, sl::kBufferTypeExposure,
                                                sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};
        }

        // Ray Reconstruction guide buffers. normal-roughness is the primary guide (roughness
        // packed in .w → ePacked). Albedo / specular-albedo / specular-hit-distance are tagged
        // only when present so RR still runs (with reduced guidance) before those G-buffers
        // exist. These sl::Resource locals must outlive slSetTagForFrame below. (VK-1245)
        sl::Resource normalRoughRes{};
        sl::Resource diffuseAlbedoRes{};
        sl::Resource specularAlbedoRes{};
        sl::Resource specHitDistRes{};
        sl::Resource specMotionRes{};
        if (useRR)
        {
            auto tagGuide = [&](vk::Image img, vk::ImageView view, VkFormat fmt,
                                sl::Resource& res, sl::BufferType type)
            {
                if (!img) return;
                res = sl::Resource{sl::ResourceType::eTex2d, img, nullptr,
                                   static_cast<VkImageView>(view),
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                res.width = inputs.renderExtent.width;
                res.height = inputs.renderExtent.height;
                res.nativeFormat = static_cast<uint32_t>(fmt);
                res.mipLevels = 1;
                res.arrayLayers = 1;
                tags[tagCount++] = sl::ResourceTag{&res, type,
                                                   sl::ResourceLifecycle::eValidUntilEvaluate, nullptr};
            };

            tagGuide(inputs.normalRoughness, inputs.normalRoughnessView,
                     inputs.normalRoughnessFormat, normalRoughRes, sl::kBufferTypeNormalRoughness);
            tagGuide(inputs.diffuseAlbedo, inputs.diffuseAlbedoView,
                     inputs.diffuseAlbedoFormat, diffuseAlbedoRes, sl::kBufferTypeAlbedo);
            tagGuide(inputs.specularAlbedo, inputs.specularAlbedoView,
                     inputs.specularAlbedoFormat, specularAlbedoRes, sl::kBufferTypeSpecularAlbedo);
            tagGuide(inputs.specularHitDistance, inputs.specularHitDistanceView,
                     inputs.specularHitDistanceFormat, specHitDistRes, sl::kBufferTypeSpecularHitDistance);
            tagGuide(inputs.specularMotionVectors, inputs.specularMotionVectorsView,
                     inputs.specularMotionVectorsFormat, specMotionRes, sl::kBufferTypeSpecularMotionVectors);
        }

        sl::Result tagResult = slSetTagForFrame(*frameToken, viewport, tags, tagCount,
                         reinterpret_cast<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmd)));
        if (!slAccepted(tagResult))
        {
            superResolutionRefusal = refusalOf(tagResult);
            overVideoMemoryBudget = false;
            static bool loggedOnce = false;
            if (!loggedOnce)
            {
                vfLogWarning("Streamline setTag failed: {} ({}) — using bilinear fallback",
                             slResultToString(tagResult), static_cast<int>(tagResult));
                loggedOnce = true;
            }
            return false;
        }

        // Evaluate — viewport handle must be chained in inputs
        const sl::BaseStructure* evalInputs[] = {&viewport};
        sl::Result evalResult = slEvaluateFeature(feature, *frameToken, evalInputs, _countof(evalInputs),
                          reinterpret_cast<sl::CommandBuffer*>(static_cast<VkCommandBuffer>(cmd)));
        overVideoMemoryBudget = evalResult == sl::Result::eWarnOutOfVRAM;
        if (overVideoMemoryBudget)
        {
            static bool loggedOnce = false;
            if (!loggedOnce)
            {
                vfLogWarning("DLSS runs, but {}", ::postprocess::overVideoMemoryBudgetText);
                loggedOnce = true;
            }
        }
        if (!slAccepted(evalResult))
        {
            if (useRR)
            {
                // Disable RR and fall back to standard DLSS so the image stays correct.
                rayReconstructionRefusal = refusalOf(evalResult);
                vfLogWarning("DLSS-D Ray Reconstruction evaluate failed: {} ({}) - falling back to standard DLSS.{}",
                             slResultToString(evalResult), static_cast<int>(evalResult),
                             evalResult == sl::Result::eErrorMissingInputParameter
                                 ? " Its G-buffer guides come from the depth prepass, which needs occlusion culling."
                                 : "");
                return false;
            }
            superResolutionRefusal = refusalOf(evalResult);
            static bool loggedOnce = false;
            if (!loggedOnce)
            {
                vfLogError("Streamline evaluate failed: {} ({})",
                           slResultToString(evalResult), static_cast<int>(evalResult));
                loggedOnce = true;
            }
            return false;
        }

        superResolutionRefusal = 0;

        // One-shot confirmation that Ray Reconstruction is driving frames, alongside which
        // demodulation guides were supplied this frame (VK-1397). Mirrors the Frame Gen /
        // Reflex status logs so RR isn't silent while it succeeds.
        if (useRR && !dlssRRActiveLogged)
        {
            dlssRRActiveLogged = true;
            vfLogInfo("DLSS-D Ray Reconstruction: active ({}) - guides: normal-roughness{}{}{}",
                      slResultToString(evalResult),
                      inputs.diffuseAlbedo ? " diffuse-albedo" : "",
                      inputs.specularAlbedo ? " specular-albedo" : "",
                      inputs.specularMotionVectors ? " specular-mv" : "");
        }
        return true;
#else
        return false;
#endif
    }

    ::postprocess::UpscaleResults UpscaleManager::getLastResults() const
    {
        ::postprocess::UpscaleResults results;
#ifdef VF_STREAMLINE_ENABLED
        const auto nameOf = [](const std::atomic<int>& stored)
        {
            const int result = stored;
            return result == 0 ? std::string() : std::string(slResultToString(static_cast<sl::Result>(result)));
        };
        results.superResolution = nameOf(superResolutionRefusal);
        results.rayReconstruction = nameOf(rayReconstructionRefusal);
        results.frameGeneration = nameOf(frameGenRefusal);
        results.reflex = nameOf(reflexRefusal);
        results.overVideoMemoryBudget = overVideoMemoryBudget;
#endif
        return results;
    }

    void UpscaleManager::resetHistory()
    {
        // The next evaluate() call will pass resetAccumulation = true
        // which is handled via sl::Constants::reset in evaluate()
    }

    void UpscaleManager::applyReflexSettings(const ::postprocess::ReflexSettings& settings)
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1831: remembered before anything can return, so the next swapchain gets what was asked for last.
        requestedReflexSettings = settings;
        if (!streamlineAvailable || !deviceSet || !reflexSupported)
        {
            reflexActive = false;
            activeReflexMode = ::postprocess::ReflexMode::Off;
            reflexRefusal = 0;
            reflexRequestGate.reset();
            return;
        }

        // VK-1804: every full post-process apply ends here (OffScreenController::applyPostProcessSettings),
        // whether Reflex changed or not. Only a request that differs from the one Streamline last accepted
        // goes to slReflexSetOptions and into the log; reflexActive / activeReflexMode already describe the
        // accepted request. A refused request is not remembered, so the next apply sends it again.
        const ReflexRequest request = reflexRequestFor(settings);
        if (!reflexRequestGate.shouldSend(request)) return;

        sl::ReflexOptions options{};
        if (!settings.enabled)
        {
            options.mode = sl::ReflexMode::eOff;
        }
        else
        {
            options.mode = (settings.mode == ::postprocess::ReflexMode::OnBoost)
                ? sl::ReflexMode::eLowLatencyWithBoost
                : sl::ReflexMode::eLowLatency;
        }
        options.frameLimitUs = 0;
        options.useMarkersToOptimize = false;

        sl::Result result = slReflexSetOptions(options);
        reflexRefusal = refusalOf(result);
        if (slAccepted(result))
        {
            reflexActive = settings.enabled;
            activeReflexMode = settings.enabled ? settings.mode : ::postprocess::ReflexMode::Off;
            // VK-1830: from now on reflexSleep runs every frame, also with Reflex Off.
            reflexOptionsAccepted = true;
        }
        else
        {
            reflexActive = false;
            activeReflexMode = ::postprocess::ReflexMode::Off;
        }
        // VK-1804: an accepted request is always logged; the same request failing again is logged once.
        if (reflexRequestGate.record(request, slAccepted(result)))
        {
            vfLogInfo("Streamline Reflex: mode={} ({})",
                      !settings.enabled ? "Off"
                          : (settings.mode == ::postprocess::ReflexMode::OnBoost ? "On+Boost" : "On"),
                      slResultToString(result));
        }
#endif
    }

    void UpscaleManager::onSwapchainCreated()
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1831: Streamline 2.14 drives Reflex through VK_NV_low_latency2 when the device has it. Its sleep mode
        // belongs to the swapchain Streamline tracks (the last one created), is set only by slReflexSetOptions, and is
        // never re-applied when a swapchain is created: the startup Off went out before any swapchain existed, and a
        // recreate dropped the mode. The gate would drop the identical request, so it is marked first; the re-send of
        // an unchanged mode is not logged. Same conditions as applyReflexSettings' early return, so the mark is always
        // consumed by the record() inside it.
        if (!streamlineAvailable || !deviceSet || !reflexSupported) return;
        reflexRequestGate.markSwapchainReplaced();
        applyReflexSettings(requestedReflexSettings);
#endif
    }

    void* UpscaleManager::acquireFrameToken(uint32_t index)
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return nullptr;

        const uint32_t slot = index % kReflexTokenRing;
        // Serialize ring access: main and render threads can hit the same slot.
        std::lock_guard<std::mutex> lock(reflexTokenMutex);
        if (reflexTokenRing[slot] != nullptr && reflexTokenIndex[slot] == index)
            return reflexTokenRing[slot];

        sl::FrameToken* token = nullptr;
        uint32_t frameIndex = index;
        sl::Result result = slGetNewFrameToken(token, &frameIndex);
        if (result != sl::Result::eOk || !token)
            return nullptr;

        reflexTokenRing[slot] = token;
        reflexTokenIndex[slot] = index;
        return token;
#else
        (void)index;
        return nullptr;
#endif
    }

    void UpscaleManager::beginReflexFrame()
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return;
        // One token per main-loop iteration. fetch_add gives a monotonic index.
        uint32_t index = reflexFrameIndex.fetch_add(1, std::memory_order_acq_rel);
        acquireFrameToken(index);
#endif
    }

    void UpscaleManager::publishRenderFrameIndex()
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable) return;
        // The index minted by the most recent beginReflexFrame() is reflexFrameIndex-1.
        lastKickedFrameIndex.store(reflexFrameIndex.load(std::memory_order_acquire) - 1,
                                   std::memory_order_release);
#endif
    }

    void UpscaleManager::reflexSleep()
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1830: every frame while Reflex is supported (Streamline's Reflex guide, 2.11.1 and 2.14.16), whatever
        // the mode, once slReflexSetOptions was accepted.
        if (!reflexSupported || !reflexOptionsAccepted) return;
        uint32_t index = reflexFrameIndex.load(std::memory_order_acquire) - 1;
        auto* token = static_cast<sl::FrameToken*>(acquireFrameToken(index));
        if (token)
            slReflexSleep(*token);
#endif
    }

#ifdef VF_STREAMLINE_ENABLED
    static sl::PCLMarker toPCLMarker(UpscaleManager::FrameMarker marker)
    {
        switch (marker)
        {
        case UpscaleManager::FrameMarker::InputPing:         return sl::PCLMarker::ePCLatencyPing;
        case UpscaleManager::FrameMarker::SimulationStart:   return sl::PCLMarker::eSimulationStart;
        case UpscaleManager::FrameMarker::RenderSubmitStart: return sl::PCLMarker::eRenderSubmitStart;
        case UpscaleManager::FrameMarker::RenderSubmitEnd:   return sl::PCLMarker::eRenderSubmitEnd;
        case UpscaleManager::FrameMarker::PresentStart:      return sl::PCLMarker::ePresentStart;
        case UpscaleManager::FrameMarker::PresentEnd:        return sl::PCLMarker::ePresentEnd;
        }
        return sl::PCLMarker::ePCLatencyPing;
    }
#endif

    void UpscaleManager::setMarkerMain(FrameMarker marker)
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1830: every frame while PCL is supported, whatever the Reflex mode.
        if (!pclSupported) return;
        uint32_t index = reflexFrameIndex.load(std::memory_order_acquire) - 1;
        auto* token = static_cast<sl::FrameToken*>(acquireFrameToken(index));
        if (token)
            slPCLSetMarker(toPCLMarker(marker), *token);
#else
        (void)marker;
#endif
    }

    void UpscaleManager::markSimulationEnd()
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1841: every frame while PCL is supported. MainLoop calls this from the render handoff, before it wakes the
        // render thread, and again after frameCallback for a frame that kicked no render. reflexFrameIndex counts the
        // minted tokens (this frame's is reflexFrameIndex-1), so the count tags the frame: only the first call sends.
        // pclSupported implies beginReflexFrame already ran, so minted is at least 1.
        if (!pclSupported) return;
        const uint32_t minted = reflexFrameIndex.load(std::memory_order_acquire);
        if (simulationEndSentFor.exchange(minted, std::memory_order_acq_rel) == minted) return;
        auto* token = static_cast<sl::FrameToken*>(acquireFrameToken(minted - 1));
        if (token)
            slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *token);
#endif
    }

    void UpscaleManager::setMarkerRender(FrameMarker marker)
    {
#ifdef VF_STREAMLINE_ENABLED
        // VK-1830: every frame while PCL is supported. pclSupported is fixed before the render thread starts;
        // reading the main-thread-written reflexActive here was a data race.
        if (!pclSupported) return;
        uint32_t index = lastKickedFrameIndex.load(std::memory_order_acquire);
        auto* token = static_cast<sl::FrameToken*>(acquireFrameToken(index));
        if (token)
            slPCLSetMarker(toPCLMarker(marker), *token);
#else
        (void)marker;
#endif
    }

    UpscaleManager::ReflexLatency UpscaleManager::getLatency() const
    {
        ReflexLatency latency{};
#ifdef VF_STREAMLINE_ENABLED
        if (!streamlineAvailable || !reflexActive) return latency;

        sl::ReflexState state{};
        if (slReflexGetState(state) != sl::Result::eOk || !state.latencyReportAvailable)
            return latency;

        // Pick the most recently completed frame (highest frameID) in the report ring.
        const sl::ReflexReport* report = nullptr;
        uint64_t newestFrameId = 0;
        for (int i = 0; i < sl::kReflexFrameReportCount; ++i)
        {
            if (state.frameReport[i].frameID >= newestFrameId)
            {
                newestFrameId = state.frameReport[i].frameID;
                report = &state.frameReport[i];
            }
        }
        if (!report)
            return latency;

        latency.gpuFrameTimeUs = report->gpuFrameTimeUs;
        if (report->presentEndTime != 0 && report->inputSampleTime != 0 &&
            report->presentEndTime > report->inputSampleTime)
        {
            latency.totalLatencyUs =
                static_cast<uint32_t>(report->presentEndTime - report->inputSampleTime);
        }
        latency.valid = (latency.gpuFrameTimeUs != 0 || latency.totalLatencyUs != 0);
#endif
        return latency;
    }

    void UpscaleManager::applyFrameGenSettings(const ::postprocess::FrameGenSettings& settings,
                                                uint32_t backBufferCount,
                                                uint32_t displayWidth, uint32_t displayHeight,
                                                uint32_t renderWidth, uint32_t renderHeight)
    {
#ifdef VF_STREAMLINE_ENABLED
        if (!deviceSet || !dlssGSupported)
        {
            // VK-1811: every full post-process apply ends here while Frame Generation is requested, so the
            // warning is written once.
            if (settings.enabled && !frameGenUnsupportedLogged)
            {
                // VK-1821: the GPU is not always the cause (the VK-1827 guard, a Windows setting, the driver).
                vfLogWarning("DLSS Frame Generation is not available: {}",
                             ::postprocess::upscaleUnsupportedText(featureSupport.frameGeneration));
                frameGenUnsupportedLogged = true;
            }
            frameGenActive = false;
            frameGenRefusal = 0;
            dlssGRequestGate.reset();
            return;
        }

        // Reflex is configured by the caller (OffScreenController) after this call,
        // which forces Reflex On when Frame Gen ends up active. We only configure DLSS-G here.
        // Always sent, like before; the outcome and the settings are kept for the resize path (VK-1808).
        const DLSSGRequest request = dlssGRequestFor(settings, backBufferCount,
                                                     displayWidth, displayHeight, renderWidth, renderHeight);
        appliedFrameGenSettings = settings;

        // VK-1811: asked before the send. False only when Streamline already holds this exact request (an
        // unchanged full apply, or sizes the resize path already sent), and then the line is not logged again.
        const bool changed = dlssGRequestGate.shouldSend(request);

        const sl::Result result = slDLSSGSetOptions(sl::ViewportHandle{0}, makeDLSSGOptions(request));
        const bool ok = slAccepted(result);
        frameGenActive = ok && settings.enabled;
        frameGenRefusal = refusalOf(result);

        // record() always runs (left of &&). It allows the log after every success and after a failure that
        // is not the one logged last; a success is logged only when the request changed.
        if (dlssGRequestGate.record(request, ok) && (changed || !ok))
        {
            if (!ok)
            {
                vfLogWarning("DLSS Frame Generation: switching {} refused ({})",
                             settings.enabled ? "on" : "off", slResultToString(result));
            }
            else if (settings.enabled)
            {
                vfLogInfo("DLSS Frame Generation: active ({}), {}x frames",
                          slResultToString(result), request.numFramesToGenerate + 1);
            }
            else
            {
                vfLogInfo("DLSS Frame Generation: disabled");
            }
        }
#else
        frameGenActive = false;
#endif
    }
}
