#pragma once

#include "ShadowTypes.hpp"
#include "VSMTypes.hpp"
#include "VSMPhysicalTilePool.hpp"
#include "VSMPageTable.hpp"
#include "ShadowPassPipeline.hpp"
#include "ShadowGPUDataManager.hpp"
#include "ShadowPassRecorder.hpp"
#include "ListedPages.hpp"
#include "TerrainShadowPipeline.hpp"
#include "VSMFeedbackPipeline.hpp"
#include "types/RenderSettings.hpp"
#include <vulkan/vulkan.hpp>
#include <memory>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace core
{
    class Device;
    class DeferredDeletionQueue;
    class ThreadCommandPoolManager;
}

namespace render
{
    namespace lighting
    {
        class GPULightBufferManager;
    }

    namespace shadow
    {
        class ShadowSystem
        {
        private:
            core::Device& device;

            // Shadow streaming: per-frame tile allocation budget
            static constexpr uint32_t MAX_NEW_PAGES_PER_FRAME = 32;
            uint32_t newPagesAllocatedThisFrame = 0;
            uint32_t pagesEvictedThisFrame = 0;
            uint32_t pagesPendingThisFrame = 0;

            std::unique_ptr<VSMPhysicalTilePool> tilePool;
            std::unique_ptr<VSMPageTable> pageTable;
            std::unique_ptr<ShadowPassPipeline> shadowPassPipeline;
            std::unique_ptr<TerrainShadowPipeline> terrainShadowPipeline;
            std::unique_ptr<ShadowGPUDataManager> gpuDataManager;
            std::unique_ptr<ShadowPassRecorder> passRecorder;
            std::unique_ptr<VSMFeedbackPipeline> feedbackPipeline;
            std::unique_ptr<core::ThreadCommandPoolManager> threadPoolManager;

            // Feedback state
            std::vector<uint32_t> prevFrameFeedback;
            bool feedbackEnabled = true;
            bool feedbackHasResults = false;
            static constexpr uint32_t EVICTION_THRESHOLD = 60; // frames before freeing unused page (~1 second at 60fps)

            std::unordered_map<uint32_t, LightShadowData> lightShadowData;

            std::vector<ShadowView> directionalShadowViews;
            std::vector<ShadowView> pointShadowViews;
            std::vector<ShadowView> spotShadowViews;

            std::unordered_map<uint32_t, int32_t> entityToShadowIndex;

            // VSM page render lists (built each frame)
            std::vector<shadow::PageRenderEntry> pageRenderList;          // legacy: static lights (all objects)
            std::vector<shadow::PageRenderEntry> staticPageRenderList;    // dual-layer: static-only objects
            std::vector<shadow::PageRenderEntry> dynamicPageRenderList;   // dual-layer: dynamic-only objects
            std::vector<shadow::TileCopyEntry> tileCopyList;              // dual-layer: static->dynamic tile copies
            ListedPages listedPages;

            // A1: bounds of dynamic (non-ShadowStatic) shadow casters, refilled each frame by the
            // renderer (mutableDynamicCasterBounds) before beginFrame. determineDynamicPages marks
            // only the VSM pages these overlap as dynamic, instead of every page whenever any
            // dynamic object exists. Reused across frames (clear + fill, no per-frame realloc).
            struct DynamicCasterBound
            {
                glm::vec3 localMin;
                glm::vec3 localMax;
                glm::mat4 modelMatrix;   // clipFromBox = lightViewProjection * modelMatrix
            };
            std::vector<DynamicCasterBound> dynamicCasterBounds;

            // VK-1741: world-space boxes whose STATIC caster geometry changed in place (a terrain
            // tile re-uploaded after a sculpt or hole edit). Cached pages re-render only when the
            // light view moves or the page is dirty, so beginFrame marks the pages these overlap
            // dirty (applyRegionInvalidations) and then forgets them.
            struct WorldRegion
            {
                glm::vec3 worldMin;
                glm::vec3 worldMax;
            };
            std::vector<WorldRegion> pendingRegionInvalidations;

            bool shadowsEnabled = true;
            ShadowQuality globalQuality = ShadowQuality::High;
            bool globalSoftShadows = true;

            // When true, RT directional shadows are overriding the directional VSM clipmap
            // full-screen (the fragment shaders sample the RT mask and never read the clipmap),
            // so rendering the clipmap pages is pure waste — buildPageRenderList() skips
            // directional lights. Set per-frame by the renderer from the GPU light buffer's
            // runtime rtShadowActive flag (true only when RT actually produced a mask).
            bool directionalRTOverrideActive = false;

            // VK-1479 B1/B2: page-binned shadow cull. When on, VSM lights render as single-layer
            // "All" bin pages (per-page GPU cull) instead of dual-layer. B2 handles every view type
            // uniformly (directional levels + spot + point faces). Default OFF; legacy is the
            // byte-identical fallback.
        public:
            // One binned view exposed to the renderer to build the GPU ShadowLevelData.
            struct ShadowBinView
            {
                glm::mat4 viewProjection;
                float depthBias = 0.0f;
                float slopeBias = 0.0f;
                float normalBias = 0.0f;
                float lodBias = 0.0f;        // B3: per-view shadow LOD bias (coarser levels coarser)
                uint32_t pagesX = 0;
                uint32_t pagesY = 0;
                uint32_t pageBaseOffset = 0; // this view's block start in the global pageBinBase
            };
        private:
            static constexpr uint32_t MAX_BIN_PAGE_TABLE_ENTRIES = 8192; // matches ShadowPageBinner
            bool shadowCullEnabled = false;
            bool binActiveThisFrame = false;         // any light produced bin pages this frame
            std::vector<ShadowBinView> binViews;     // all binned views (levels + spot + faces)
            std::vector<uint32_t> binPageBase;       // global pageBinBase[globalIdx] = renderSlot or INVALID
            uint32_t binNextPageBaseOffset = 0;      // running global page offset while building
            std::vector<uint32_t> binGlobalRequests; // global page indices of rendering bin pages (scratch)
            std::vector<size_t> binEntryIndices;     // pageRenderList indices to back-fill binSlot (scratch)

            // Directional clipmap settings (applied at directional-light registration).
            uint32_t clipmapLevelCount = ShadowConstants::DEFAULT_CLIPMAP_LEVELS;
            float clipmapBaseExtent = ShadowConstants::DEFAULT_CLIPMAP_BASE_EXTENT;
            float clipmapDepthRange = ShadowConstants::DEFAULT_CLIPMAP_DEPTH_RANGE;
            float globalDepthBias = 0.005f;
            float globalSlopeBias = 1.5f;
            float globalNormalBias = 0.02f;
            bool initialized = false;
            bool needsUpdate = true;
            bool poolFirstUse = true;
            uint32_t frameCounter = 0;

            // Camera tracking for shadow priority
            glm::vec3 lastCameraPosition{0.0f};
            static constexpr float CAMERA_MOVE_EPSILON = 0.001f;

            // VSM light index counter
            uint32_t nextVSMLightIndex = 0;

            struct ShadowCacheStats
            {
                uint32_t totalStaticLights = 0;
                uint32_t renderedThisFrame = 0;
                // Page-level cache stats
                uint32_t totalPages = 0;
                uint32_t renderedPages = 0;
                uint32_t cachedPages = 0;
                // Dual-layer stats
                uint32_t staticPagesRendered = 0;
                uint32_t dynamicPagesRendered = 0;
                uint32_t tileCopiesThisFrame = 0;
                uint32_t dynamicTilesAllocated = 0;
            };

            mutable ShadowCacheStats lastCacheStats{};

            lighting::GPULightBufferManager* lightBufferManager = nullptr;

        public:
            explicit ShadowSystem(core::Device& device);
            ~ShadowSystem();

            ShadowSystem(const ShadowSystem&) = delete;
            ShadowSystem& operator=(const ShadowSystem&) = delete;

            void init();
            void cleanup();

            void initShadowPass(vk::DescriptorSetLayout perDrawLayout,
                                vk::DescriptorSetLayout meshletDataLayout,
                                vk::DescriptorSetLayout vertexDataLayout,
                                vk::DescriptorSetLayout boneMatrixLayout);

            void updateCameraDescriptor(vk::Buffer cameraBuffer, vk::DeviceSize bufferSize);
            [[nodiscard]] vk::DescriptorSet getShadowCameraDescSet() const;

            void initTerrainShadowPass(vk::DescriptorSetLayout terrainDataLayout,
                                        vk::DescriptorSetLayout terrainMeshletLayout,
                                        vk::DescriptorSetLayout terrainVertexLayout);

            [[nodiscard]] bool registerLight(uint32_t entityId, ShadowMapType type, const ShadowSettings& settings = {});
            void unregisterLight(uint32_t entityId);

            [[nodiscard]] int32_t getShadowViewIndex(uint32_t entityId) const;

            void beginFrame(const glm::mat4& cameraView,
                            const glm::mat4& cameraProjection,
                            float cameraNear,
                            float cameraFar,
                            const std::unordered_set<uint32_t>* visibleLightIds = nullptr);

            void uploadToGPU(vk::CommandBuffer cmd);

            void recordShadowPass(vk::CommandBuffer cmd,
                                   const ShadowPassParams& params,
                                   const TerrainShadowPassParams* terrainParams = nullptr);

            [[nodiscard]] vk::DescriptorSetLayout getShadowDataLayout() const;
            [[nodiscard]] vk::DescriptorSet getShadowDataDescSet() const;
            [[nodiscard]] vk::DescriptorSetLayout getShadowTextureLayout() const;
            [[nodiscard]] vk::DescriptorSet getShadowTextureDescSet() const;

            [[nodiscard]] bool isShadowsEnabled() const { return shadowsEnabled; }

            // See directionalRTOverrideActive. Call before beginFrame() each frame; when true,
            // the directional clipmap pages are not rendered (RT overrides them full-screen).
            void setDirectionalRTOverrideActive(bool active) { directionalRTOverrideActive = active; }

            // A1: the renderer fills this reused buffer with dynamic shadow-caster bounds
            // (resolved GPU object data) each frame BEFORE beginFrame(); determineDynamicPages
            // consumes it to mark only the pages a dynamic caster overlaps.
            [[nodiscard]] std::vector<DynamicCasterBound>& mutableDynamicCasterBounds() { return dynamicCasterBounds; }

            // VK-1479 B1 page-binned cull. Toggling invalidates all pages so they re-render (and
            // the page table is repointed at the static tile) on the next frame.
            void setShadowCullEnabled(bool enabled);
            [[nodiscard]] bool isShadowCullEnabled() const { return shadowCullEnabled; }
            // Per-frame bin outputs consumed by the renderer's ShadowPageBinner (valid when active).
            [[nodiscard]] bool isShadowBinActive() const { return binActiveThisFrame; }
            [[nodiscard]] const std::vector<ShadowBinView>& getShadowBinViews() const { return binViews; }
            [[nodiscard]] const std::vector<uint32_t>& getShadowBinPageBase() const { return binPageBase; }

            [[nodiscard]] ShadowQuality getGlobalQuality() const { return globalQuality; }

            [[nodiscard]] float getGlobalDepthBias() const { return globalDepthBias; }
            [[nodiscard]] float getGlobalSlopeBias() const { return globalSlopeBias; }
            [[nodiscard]] float getGlobalNormalBias() const { return globalNormalBias; }
            [[nodiscard]] uint32_t getClipmapLevelCount() const { return clipmapLevelCount; }
            [[nodiscard]] float getClipmapBaseExtent() const { return clipmapBaseExtent; }
            [[nodiscard]] float getClipmapDepthRange() const { return clipmapDepthRange; }
            void applyRenderSettings(const types::RenderSettings& settings);

            // Shadow caching for static lights
            void invalidateStaticShadow(uint32_t entityId);
            void invalidateAllStaticShadows();
            void updateStaticFlags();

            // Scene change notification — marks ALL shadow pages dirty
            void notifySceneChanged();

            // VK-1741: static geometry inside this world-space box changed in place. The next
            // beginFrame marks dirty, in every shadowed light, only the pages the box overlaps, so
            // the change shows in cached shadows without re-rendering every page.
            void invalidateWorldRegion(const glm::vec3& worldMin, const glm::vec3& worldMax);

            [[nodiscard]] ShadowCacheStats getShadowCacheStats() const;

            [[nodiscard]] uint32_t getActiveShadowCasterCount() const;
            [[nodiscard]] uint32_t getActiveShadowViewCount() const;
            [[nodiscard]] float getPoolUtilization() const;

            // VK-1816: tile streaming since the last beginFrame, which runs per view. Tiles handed out by
            // registerLight are not in `allocated`: they bypass the per-frame budget.
            struct PageStreamingStats
            {
                uint32_t allocated = 0;
                uint32_t evicted = 0;
                uint32_t pending = 0; // wanted pages still without a tile
            };
            [[nodiscard]] PageStreamingStats getPageStreamingStats() const
            {
                return {newPagesAllocatedThisFrame, pagesEvictedThisFrame, pagesPendingThisFrame};
            }

            [[nodiscard]] VSMPhysicalTilePool* getTilePool() const { return tilePool.get(); }
            [[nodiscard]] bool isInitialized() const { return initialized; }

            void setLightBufferManager(lighting::GPULightBufferManager* manager) { lightBufferManager = manager; }

            [[nodiscard]] const std::vector<ShadowView>& getDirectionalShadowViews() const { return directionalShadowViews; }
            [[nodiscard]] const std::vector<ShadowView>& getPointShadowViews() const { return pointShadowViews; }
            [[nodiscard]] const std::vector<ShadowView>& getSpotShadowViews() const { return spotShadowViews; }

            [[nodiscard]] std::vector<ShadowDebugInfo> getShadowDebugInfo() const;
            [[nodiscard]] ShadowRecordingStats getShadowRecordingStats() const;

            struct PerLightStats
            {
                uint32_t entityId = 0;
                uint32_t type = 0; // 1=spot, 2=point
                uint32_t pagesAllocated = 0;
                uint32_t pagesDirty = 0;
                uint32_t pagesCached = 0;
            };
            [[nodiscard]] std::vector<PerLightStats> getPerLightStats() const;

            // GPU Feedback (Phase 2)
            void dispatchFeedback(vk::CommandBuffer cmd, vk::ImageView depthView,
                                  const glm::mat4& invViewProjection,
                                  uint32_t screenWidth, uint32_t screenHeight);
            void copyFeedbackToStaging(vk::CommandBuffer cmd);
            // Once per frame, before copyFeedbackToStaging().
            void readBackFeedback();
            [[nodiscard]] bool isFeedbackEnabled() const { return feedbackEnabled && initialized; }

            struct PageDimensions
            {
                uint32_t x = 0;
                uint32_t y = 0;
                bool valid = false;
            };

        private:
            void applyFeedbackAllocations();
            bool allocateVSMPages(LightShadowData& data);
            void freeVSMPages(LightShadowData& data);

            // Shadow streaming: evict lowest-priority page to make room (O(1) via pre-built cache)
            struct EvictionCandidate
            {
                float priority;
                uint32_t lastUsedFrame;
                uint32_t entityId;
                uint32_t pageIdx;
                bool operator>(const EvictionCandidate& o) const
                {
                    if (priority != o.priority) return priority > o.priority;
                    return lastUsedFrame > o.lastUsedFrame;
                }
            };
            std::vector<EvictionCandidate> evictionHeap;
            // A2: the eviction heap is rebuilt lazily. beginFrame only marks it dirty; the O(all
            // resident pages) rebuild happens on the first eviction request of a frame (reached
            // only when the physical tile pool is exhausted), so steady-state cost is zero.
            bool evictionHeapDirty = true;
            void markEvictionHeapDirty() { evictionHeapDirty = true; }
            void ensureEvictionHeap();
            void buildEvictionHeap();
            uint32_t evictLowestPriorityPage(float requestingPriority);

            // Per-type VSM page allocation helpers
            PageDimensions allocateSpotPages(LightShadowData& data, uint32_t maxPages);
            PageDimensions allocatePointPages(LightShadowData& data, uint32_t maxPages);
            bool allocatePhysicalTiles(LightShadowData& data, uint32_t pagesX, uint32_t pagesY);
            // Directional clipmap reserves a page-table block but defers physical tiles to
            // feedback (a full clipmap is too large to allocate eagerly).
            bool allocateDirectionalBlock(LightShadowData& data);
            [[nodiscard]] uint32_t clipmapPagesPerLevel() const;

            // Debug info helpers
            void addSingleViewDebugInfo(std::vector<ShadowDebugInfo>& infos, ShadowMapType type) const;

            // beginFrame helpers
            struct PointLightRef { LightShadowData* data; glm::mat4 worldMatrix; float radius; };
            struct SpotLightRef { LightShadowData* data; glm::mat4 worldMatrix; float outerAngle; float range; };
            struct DirectionalLightRef { LightShadowData* data; glm::vec3 direction; };

            void classifyLightsForUpdate(
                std::vector<PointLightRef>& pointLights,
                std::vector<SpotLightRef>& spotLights,
                std::vector<DirectionalLightRef>& directionalLights);
            void updateShadowCacheAfterRender();

            void updatePointCubeShadowMatrices(LightShadowData& data, uint32_t entityId);
            void updatePointCubeShadowMatricesFromData(LightShadowData& data,
                                                        const glm::mat4& worldMatrix, float radius);
            void updateSpotShadowMatrices(LightShadowData& data, uint32_t entityId);
            void updateSpotShadowMatricesFromData(LightShadowData& data,
                                                    const glm::mat4& worldMatrix,
                                                    float outerAngle, float range);
            void updateDirectionalShadowMatricesFromData(LightShadowData& data,
                                                         const glm::vec3& lightDirection);
            void collectShadowViewsForGPU(const std::unordered_set<uint32_t>* visibleLightIds);
            void buildPageRenderList();
            void determineDynamicPages();
            void markDynamicPagesForLight(LightShadowData& data);
            void applyRegionInvalidations();
            void markRegionPagesDirtyForLight(LightShadowData& data, const WorldRegion& region);
            void buildSingleViewPageRenderList(LightShadowData& data);
            void buildPointPageRenderList(LightShadowData& data);
            void buildClipmapPageRenderList(LightShadowData& data);
            void addPageToRenderLists(LightShadowData& data, uint32_t pageIdx,
                                      const glm::mat4& cropViewProjection,
                                      const ShadowView& view, bool isDirty);
            void addStaticLightPage(LightShadowData& data, uint32_t pageIdx,
                                     const glm::mat4& cropVP, const ShadowView& view,
                                     bool isDirty, bool forceRender);
            void addDualLayerPage(LightShadowData& data, uint32_t pageIdx,
                                   const glm::mat4& cropVP, const ShadowView& view,
                                   bool isDirty, bool forceRender);
            // B2: register a binned view (directional level / spot / point face); returns its
            // pageBaseOffset in the global page table, or UINT32_MAX if that would overflow (the
            // caller then skips binning that view and falls back to legacy for it).
            uint32_t registerBinView(const glm::mat4& vp, const ShadowView& view,
                                     uint32_t pagesX, uint32_t pagesY, float lodBias = 0.0f);
            // Single-layer "All" bin page. Renders into the static tile (repoints the page table
            // there), records globalPageIndex + the pageRenderList index into the member scratch.
            // Returns true if it rendered (not cached).
            bool addBinPage(LightShadowData& data, uint32_t pageIdx, uint32_t globalPageIndex,
                            const glm::mat4& cropVP, const ShadowView& view, bool isDirty);
            // After all lights: assign render slots over the global page space, back-fill binSlots.
            void finalizeBinPages();
            void allocateDynamicTile(LightShadowData& data, uint32_t pageIdx);
            void freeDynamicTileIfExpired(LightShadowData& data, uint32_t pageIdx, uint32_t physTile);
            void allocateNonStaticLightPages(LightShadowData& data);
            void allocateStaticLightPages(LightShadowData& data, bool allowEviction);
        };
    }
}
