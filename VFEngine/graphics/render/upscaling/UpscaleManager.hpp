#pragma once

#include "ResolutionManager.hpp"
#include "ReflexRequestGate.hpp"
#include "StreamlineRequestGate.hpp"
#include "../../../utilities/postprocess/PostProcessTypes.hpp"
#include "../../../utilities/postprocess/UpscaleResults.hpp"
#include "../../../utilities/postprocess/UpscaleSupport.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <vector>
#include <atomic>
#include <mutex>
#include <cstdint>

namespace core
{
    class Device;
    class SwapChain;
}

namespace render::upscaling
{
    /// Input resources for a single upscale evaluation.
    struct UpscaleInputs
    {
        vk::Image colorInput;         // Jittered HDR color at render resolution
        vk::ImageView colorView;
        vk::Image depthInput;         // Depth at render resolution
        vk::ImageView depthView;
        vk::Image motionVectors;      // previous - current, NDC, jitter-free (R16G16_SFLOAT, VK-1662)
        vk::ImageView motionView;
        vk::Image reactiveMask;       // Transparency/particle mask (R8_UNORM)
        vk::ImageView reactiveView;
        vk::Image exposureImage;      // 1x1 R32_SFLOAT: the linear exposure the tonemapper applies (VK-1663)
        vk::ImageView exposureView;
        vk::Image output;             // Upscaled output at display resolution
        vk::ImageView outputView;

        // DLSS-D (Ray Reconstruction) guide buffers (VK-1245). Only consumed when Ray
        // Reconstruction is the active upscaler; left null otherwise. normalRoughness is the
        // depth-prepass normal target (roughness packed in .w → DLSSDNormalRoughnessMode::ePacked).
        // diffuseAlbedo / specularAlbedo / specularHitDistance are optional: tagged only when
        // present, so RR degrades gracefully until those G-buffers exist.
        vk::Image normalRoughness;
        vk::ImageView normalRoughnessView;
        vk::Image diffuseAlbedo;
        vk::ImageView diffuseAlbedoView;
        vk::Image specularAlbedo;
        vk::ImageView specularAlbedoView;
        vk::Image specularHitDistance;
        vk::ImageView specularHitDistanceView;
        // Specular motion vectors satisfy RR's "specular MV OR specular hit-distance"
        // requirement. On a raster engine with no RT reflections, specular reflections
        // stay on the primary surface, so reusing the regular dense motion vectors here is
        // both correct and free (NVIDIA prefers specular MV over hit distance). (VK-1397)
        vk::Image specularMotionVectors;
        vk::ImageView specularMotionVectorsView;
        vk::Extent2D renderExtent;
        vk::Extent2D displayExtent;
        glm::vec2 jitterOffset{0.0f};   // render px the projection jitter moved the image by (+y down)
        float deltaTime = 0.016f;
        bool resetAccumulation = false; // True on camera cuts / teleports
        VkFormat colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkFormat depthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        VkFormat motionFormat = VK_FORMAT_R16G16_SFLOAT;
        VkFormat outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkFormat reactiveFormat = VK_FORMAT_R8_UNORM;
        VkFormat normalRoughnessFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkFormat diffuseAlbedoFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkFormat specularAlbedoFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkFormat specularHitDistanceFormat = VK_FORMAT_R16_SFLOAT;
        VkFormat specularMotionVectorsFormat = VK_FORMAT_R16G16_SFLOAT;

        // Camera data required by Streamline common constants. The projections must NOT contain the TAA jitter
        // (sl_consts.h: "All matrices ... must NOT contain temporal AA jitter offset"); it goes in jitterOffset.
        glm::mat4 viewMatrix{1.0f};
        glm::mat4 unjitteredProjection{1.0f};
        glm::mat4 prevViewMatrix{1.0f};
        glm::mat4 prevUnjitteredProjection{1.0f};
        glm::vec3 cameraPosition{0.0f};
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
    };

    /// Manages DLSS upscaling via NVIDIA Streamline SDK.
    /// All Streamline calls are behind #ifdef VF_STREAMLINE_ENABLED.
    class UpscaleManager
    {
    public:
        UpscaleManager() = default;
        ~UpscaleManager();

        UpscaleManager(const UpscaleManager&) = delete;
        UpscaleManager& operator=(const UpscaleManager&) = delete;

        /// Initialize Streamline. Call BEFORE Vulkan instance creation.
        /// Returns true if Streamline loaded successfully.
        static bool initStreamline();

        /// Provide Vulkan device info to Streamline. Call AFTER device creation.
        bool setVulkanDevice(core::Device& device);

        /// Shut down Streamline. Call before device destruction.
        void shutdown();

        /// Check feature availability (call after setVulkanDevice).
        bool isDLSSSupported() const { return dlssSupported; }
        bool isDLSSGSupported() const { return dlssGSupported; }
        /// DLSS-D (Ray Reconstruction). Requires a valid NGX app identity (VK-1245).
        bool isDLSSRRSupported() const { return dlssRRSupported; }
        /// True when Ray Reconstruction is the upscaler driving this frame (selected and not
        /// disabled by a runtime evaluate failure).
        bool isDLSSRRActive() const { return dlssRRActive && rayReconstructionRefusal == 0; }
        /// True when Ray Reconstruction is selected but Streamline refused it (getLastResults names the result).
        bool isDLSSRREvalFailed() const { return dlssRRActive && rayReconstructionRefusal != 0; }
        /// True when the engine's RTShadowDenoiser should be skipped because Ray Reconstruction
        /// will denoise the shadows instead (unless the user forces the traditional denoiser, or
        /// RR has fallen back after a runtime failure).
        static bool shouldBypassShadowDenoiser()
        {
            return instance && instance->isDLSSRRActive() && !instance->forceTraditionalDenoiser;
        }

        /// Frame Generation (DLSS 3.x)
        void applyFrameGenSettings(const ::postprocess::FrameGenSettings& settings,
                                   uint32_t backBufferCount,
                                   uint32_t displayWidth, uint32_t displayHeight,
                                   uint32_t renderWidth, uint32_t renderHeight);
        bool isFrameGenActive() const { return frameGenActive; }

        /// Reflex low-latency mode (NVIDIA-only; required for DLSS Frame Gen).
        void applyReflexSettings(const ::postprocess::ReflexSettings& settings);
        /// VK-1831: call after every swapchain creation (startup and every recreate), while the render thread is
        /// idle; never from the render thread. Re-sends the last requested (effective) Reflex settings, because
        /// Streamline 2.14's VK_NV_low_latency2 path keeps the sleep mode per swapchain and never re-applies it
        /// to a new one.
        void onSwapchainCreated();
        bool isReflexSupported() const { return reflexSupported; }
        bool isReflexActive() const { return reflexActive; }
        ::postprocess::ReflexMode getActiveReflexMode() const { return activeReflexMode; }

        /// Per-frame latency markers for Reflex/PCL. VK-1830: Streamline wants the sleep and the markers every
        /// frame whenever the features are supported, also with Reflex Off: the sleep runs while Reflex is
        /// supported and Streamline accepted its options once, the markers while PCL is supported.
        /// Ping/SimulationStart/sleep/state are main-thread only; SimulationEnd comes from the render handoff
        /// (markSimulationEnd, VK-1841); submit/present markers run on the render thread (slPCLSetMarker/slReflexSleep
        /// are thread-safe).
        enum class FrameMarker
        {
            InputPing,
            SimulationStart,
            RenderSubmitStart,
            RenderSubmitEnd,
            PresentStart,
            PresentEnd
        };

        /// MAIN THREAD: acquire this frame's Streamline token (call once at frame start).
        void beginReflexFrame();
        /// MAIN THREAD: invoke the Reflex sleep for the current frame (after beginReflexFrame).
        void reflexSleep();
        /// MAIN THREAD: publish the current frame index to the render thread (before kicking it).
        void publishRenderFrameIndex();
        /// MAIN THREAD: emit a marker using the main-thread frame token.
        void setMarkerMain(FrameMarker marker);
        /// RENDER THREAD: emit a marker using the re-fetched render frame token.
        void setMarkerRender(FrameMarker marker);
        /// VK-1841: SimulationEnd on the main-thread frame token, sent at most once per token. MainLoop's render
        /// handoff calls it (the frame graph's "Render" task, while the main thread waits in frameCallback) just
        /// before FrameSynchronizer::endFrame() wakes the render thread, so it precedes that token's
        /// RenderSubmitStart; MainLoop calls it again after frameCallback, which sends it only for a frame that
        /// kicked no render.
        void markSimulationEnd();
        /// MAIN THREAD: VK-1840: the id of Streamline's PCL stats ping message (sl::PCLState::statsWindowMessage),
        /// 0 when PCL is unsupported or Streamline gave none. Fixed in setVulkanDevice. MainLoop sends InputPing only
        /// when this message arrived in the main thread's queue (window::PclPingWatcher).
        uint32_t getPclStatsWindowMessage() const { return pclStatsWindowMessage; }

        struct ReflexLatency
        {
            bool valid = false;
            uint32_t gpuFrameTimeUs = 0;
            uint32_t totalLatencyUs = 0;
        };
        /// MAIN THREAD ONLY: query the latest Reflex latency report (slReflexGetState).
        ReflexLatency getLatency() const;

        /// Determine the active upscale mode based on settings and hardware.
        ::postprocess::UpscaleMode resolveActiveMode(::postprocess::UpscaleMode requested) const;

        /// Set options for the active upscaler (mode, quality, output resolution).
        void applySettings(const ::postprocess::UpscaleSettings& settings,
                           uint32_t outputWidth, uint32_t outputHeight);

        /// VK-1808: re-sends the size-dependent Streamline options after a size change, for the sizes the
        /// ResolutionManager now holds: the DLSS output size and, while Frame Generation is active, its
        /// colour and depth/motion-vector sizes and back-buffer count. Only what differs from the request Streamline
        /// last accepted is sent. Never switches a feature on or off and never re-arms Ray Reconstruction:
        /// that stays with the full post-process apply. Returns true when a new DLSS output size was
        /// accepted (the caller restarts temporal accumulation).
        bool refreshSizeDependentOptions(uint32_t backBufferCount);

        /// Evaluate the upscaler for the current frame. Returns true on success.
        bool evaluate(vk::CommandBuffer cmd, uint32_t frameIndex,
                      const UpscaleInputs& inputs);

        /// Reset temporal history (camera cut, scene transition).
        void resetHistory();

        /// Resolution manager for internal vs display resolution.
        ResolutionManager& getResolutionManager() { return resolutionManager; }
        const ResolutionManager& getResolutionManager() const { return resolutionManager; }

        bool isActive() const { return activeMode != ::postprocess::UpscaleMode::Off; }
        ::postprocess::UpscaleMode getActiveMode() const { return activeMode; }


        /// Query Streamline's required Vulkan extensions (call after initStreamline, before device creation)
        static std::vector<const char*> getRequiredInstanceExtensions();
        static std::vector<const char*> getRequiredDeviceExtensions();

        /// VK-1821: why DLSS SR, Frame Generation, Reflex or Ray Reconstruction is unsupported. Fixed in
        /// setVulkanDevice, before the render thread starts.
        const ::postprocess::UpscaleSupport& getFeatureSupport() const { return featureSupport; }

        /// VK-1986: the Streamline result that stopped each supported feature, and whether the last upscaled frame was
        /// made over the video memory budget. Any thread.
        ::postprocess::UpscaleResults getLastResults() const;

        static bool isStreamlineAvailable() { return streamlineAvailable; }
        static bool isDLSSAvailable() { return instance && instance->dlssSupported; }
        static bool isDLSSGAvailable() { return instance && instance->dlssGSupported; }
        static const UpscaleManager* getInstance() { return instance; }
        /// Mutable singleton accessor for the per-frame marker/sleep API (MainLoop, RenderManager).
        static UpscaleManager* getMutableInstance() { return instance; }

    private:
        ResolutionManager resolutionManager;

        ::postprocess::UpscaleMode activeMode = ::postprocess::UpscaleMode::Off;
        bool dlssSupported = false;
        bool dlssGSupported = false;
        bool dlssRRSupported = false;
        bool dlssRRActive = false;      // Ray Reconstruction selected as the active upscaler
        bool forceTraditionalDenoiser = false; // keep RTShadowDenoiser on for A/B even under RR
        // VK-1986: the sl::Result that stopped each feature, 0 (eOk) = none; int, because sl.h stays out of this
        // header. evaluate() writes on the render thread, the main thread reads. A Ray Reconstruction result makes the
        // upscaler run standard DLSS instead of failing every frame; applySettings clears it, so toggling RR retries.
        std::atomic<int> superResolutionRefusal{0};
        std::atomic<int> rayReconstructionRefusal{0};
        std::atomic<int> frameGenRefusal{0};
        std::atomic<int> reflexRefusal{0};
        std::atomic<bool> overVideoMemoryBudget{false};
        // One-shot guard so RR logs an "active (Ok)" line once per activation (mirrors the
        // Frame Gen / Reflex status logs), instead of being silent while it succeeds. (VK-1397)
        bool dlssRRActiveLogged = false;
        // Quality of the active upscaler, cached so the per-frame DLSS-D options call (in
        // evaluate, render thread) can map quality→DLSSMode without re-reading settings.
        ::postprocess::UpscaleQuality activeQuality = ::postprocess::UpscaleQuality::Quality;
        bool deviceSet = false;
        bool frameGenActive = false;

        bool reflexSupported = false;
        bool reflexActive = false;
        // VK-1830: PCL (the latency markers) is supported. Set once in setVulkanDevice, before the render thread
        // starts, and read by it in setMarkerRender, so it needs no atomic.
        bool pclSupported = false;
        // VK-1840: the id of Streamline's PCL stats ping message, read once in queryFeatureSupport on the main thread
        // before the render thread starts; 0 = no PCL or no message. Reset at shutdown. Main thread only.
        uint32_t pclStatsWindowMessage = 0;
        // VK-1830: Streamline accepted slReflexSetOptions at least once (setVulkanDevice sends Off). Its guide
        // wants the options set before the first slReflexSleep. Main thread only.
        bool reflexOptionsAccepted = false;
        // VK-1827: copied from core::Device::validationWrapsHandles() in setVulkanDevice. True only when the
        // validation layer still wraps handles; queryFeatureSupport then turns Reflex and DLSS-G off.
        bool validationWrapsHandles = false;
        // VK-1821: written at the end of queryFeatureSupport, after the guard above has decided.
        ::postprocess::UpscaleSupport featureSupport;
        ::postprocess::ReflexMode activeReflexMode = ::postprocess::ReflexMode::Off;
        // VK-1804: applyReflexSettings runs at the end of every full post-process apply. The gate
        // lets only a request that differs from the one Streamline last accepted reach
        // slReflexSetOptions and the log.
        ReflexRequestGate reflexRequestGate;
        // VK-1831: the settings of the last applyReflexSettings call (already the effective ones: Frame Generation's
        // forced On included), which onSwapchainCreated sends again to every new swapchain.
        ::postprocess::ReflexSettings requestedReflexSettings{};

        // Shared per-frame Streamline frame token. The main thread is the authority:
        // it mints a token each frame (monotonic index) and publishes the index it
        // handed to the render thread. The render thread re-fetches the token by that
        // index (slGetNewFrameToken is thread-safe and idempotent per index), so both
        // threads agree on one token without sharing a recyclable pointer across the
        // ~1-frame pipeline. Stored as void* so sl.h stays out of this header.
        static constexpr uint32_t kReflexTokenRing = 3; // SL: <= 3 frames in flight
        void* reflexTokenRing[kReflexTokenRing] = {};
        uint32_t reflexTokenIndex[kReflexTokenRing] = {};
        std::atomic<uint32_t> reflexFrameIndex{0};
        std::atomic<uint32_t> lastKickedFrameIndex{0};
        // VK-1841: the reflexFrameIndex (the count of minted tokens) whose SimulationEnd went out; 0 = none yet. Set by
        // the render handoff; MainLoop's fallback reads it on the main thread once the frame graph has finished.
        std::atomic<uint32_t> simulationEndSentFor{0};
        // acquireFrameToken() reads/writes the ring slots from both the main thread
        // (beginReflexFrame/reflexSleep/setMarkerMain; markSimulationEnd from the render handoff
        // while the main thread waits) and the render thread
        // (setMarkerRender), which can target the same slot in a frame. The two ring
        // fields (pointer + index) must be read/written as a unit, so guard them with
        // a small mutex — this is off the per-draw hot path (a handful of calls/frame).
        std::mutex reflexTokenMutex;

        // VK-1808: the DLSS and DLSS-G options Streamline last accepted. The full post-process apply always
        // sends and records; refreshSizeDependentOptions (the resize path) sends only what differs.
        // VK-1811: the full apply asks dlssGRequestGate before it sends, and logs Frame Generation only when
        // the request or its outcome changed.
        StreamlineRequestGate<DLSSRequest> dlssRequestGate;
        StreamlineRequestGate<DLSSGRequest> dlssGRequestGate;
        // The Frame Generation settings of the last applyFrameGenSettings call: the frame count the resize
        // path re-sends with the new sizes.
        ::postprocess::FrameGenSettings appliedFrameGenSettings{};
        // VK-1811: "DLSS Frame Generation is not available" was written. Support is decided once,
        // when the device is set (queryFeatureSupport), so the warning is written once per process.
        bool frameGenUnsupportedLogged = false;

        // Resolve the FrameToken (void*) for a given monotonic frame index, fetching
        // and caching it in the ring if absent. Returns nullptr when Streamline is down.
        void* acquireFrameToken(uint32_t index);

        static inline bool streamlineAvailable = false;
        static inline bool streamlineInitialized = false;
        static inline UpscaleManager* instance = nullptr;

        void queryFeatureSupport();
    };
}
