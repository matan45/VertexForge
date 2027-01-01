#include "GPUDrivenRenderer.hpp"
// VK-1443: full manager types (forward-declared in GPUDrivenRenderer.hpp) dereferenced
// by the compute dispatch paths in this TU.
#include "../occlusion/LightOcclusionCulling.hpp"
#include "../volumetric/FogVolumeBufferManager.hpp"
#include "../volumetric/VolumetricFogComputePlan.hpp"
#include "../raytracing/AccelerationStructureManager.hpp"
#include "../raytracing/RTShadowProfiler.hpp"
#include "../common/UniformBufferUpdate.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Device.hpp"
#include "components/Components.hpp"
#include "scene/EntityRegistry.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <cstring>
#include <thread>

#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

namespace render::gpudriven
{
    void GPUDrivenRenderer::collectShadowVisibleLights(std::unordered_set<uint32_t>& outLights, bool& outHasFilter)
    {
        outHasFilter = false;
        outLights.clear();

        if (lightCulling.useBVH && !lightCulling.visibleLightIds.empty())
        {
            outLights = lightCulling.visibleLightIds;
            outHasFilter = true;
        }

        if (lightCulling.useOcclusion && lightCulling.hasPrevFrameOcclusionData && !lightCulling.prevFrameOccludedLights.empty())
        {
            if (outHasFilter)
            {
                for (uint32_t occludedId : lightCulling.prevFrameOccludedLights)
                    outLights.erase(occludedId);
            }
            else
            {
                auto& registry = scene::EntityRegistry::getRegistry();
                for (auto entity : registry.view<components::PointLightComponent>())
                {
                    uint32_t entityId = static_cast<uint32_t>(entity);
                    if (!lightCulling.prevFrameOccludedLights.contains(entityId))
                        outLights.insert(entityId);
                }
                for (auto entity : registry.view<components::SpotLightComponent>())
                {
                    uint32_t entityId = static_cast<uint32_t>(entity);
                    if (!lightCulling.prevFrameOccludedLights.contains(entityId))
                        outLights.insert(entityId);
                }
                outHasFilter = true;
            }
        }
    }

    void GPUDrivenRenderer::buildAndDispatchLightOcclusion(vk::CommandBuffer cmd)
    {
        // Tests the lights against the main camera's Hi-Z, once per frame.
        if (GPUDrivenRenderer::isThreadLocalRTTContext()) return;

        if (!lightCulling.useOcclusion || !lightOcclusionCulling || !lightOcclusionCulling->isInitialized())
            return;

        std::vector<occlusion::GPULightBounds> lightBounds;
        auto& registry = scene::EntityRegistry::getRegistry();

        auto pointView = registry.view<components::PointLightComponent, components::WorldTransformComponent>();
        for (auto entity : pointView)
        {
            uint32_t entityId = static_cast<uint32_t>(entity);
            if (lightCulling.useBVH && !lightCulling.visibleLightIds.empty() && !lightCulling.visibleLightIds.contains(entityId))
                continue;

            const auto& light = pointView.get<components::PointLightComponent>(entity);
            const auto& transform = pointView.get<components::WorldTransformComponent>(entity);
            glm::vec3 position = glm::vec3(transform.worldMatrix[3]);

            occlusion::GPULightBounds bounds{};
            bounds.positionRadius = glm::vec4(position, light.radius);
            bounds.direction = glm::vec4(0.0f);
            bounds.entityId = entityId;
            bounds.lightType = static_cast<uint32_t>(occlusion::LightOcclusionType::Point);
            lightBounds.push_back(bounds);
        }

        auto spotView = registry.view<components::SpotLightComponent, components::WorldTransformComponent>();
        for (auto entity : spotView)
        {
            uint32_t entityId = static_cast<uint32_t>(entity);
            if (lightCulling.useBVH && !lightCulling.visibleLightIds.empty() && !lightCulling.visibleLightIds.contains(entityId))
                continue;

            const auto& light = spotView.get<components::SpotLightComponent>(entity);
            const auto& transform = spotView.get<components::WorldTransformComponent>(entity);
            glm::vec3 position = glm::vec3(transform.worldMatrix[3]);
            glm::vec3 forward = glm::normalize(glm::vec3(transform.worldMatrix * glm::vec4(0.0f, 0.0f, -1.0f, 0.0f)));

            occlusion::GPULightBounds bounds{};
            bounds.positionRadius = glm::vec4(position, light.range);
            bounds.direction = glm::vec4(forward, light.outerAngle);
            bounds.entityId = entityId;
            bounds.lightType = static_cast<uint32_t>(occlusion::LightOcclusionType::Spot);
            lightBounds.push_back(bounds);
        }

        if (!lightBounds.empty())
        {
            lightOcclusionCulling->updateLights(lightBounds);
            lightOcclusionCulling->recordLightUpload(cmd);

            const auto& camData = cameraBuffer->getData();
            glm::mat4 viewProj = camData.projection * camData.view;
            lightOcclusionCulling->updateCamera(viewProj, glm::vec3(camData.cameraPosition), camData.cameraPosition.w);

            lightOcclusionCulling->cull(cmd);
            lightOcclusionCulling->copyResultsToStaging(cmd);
        }
    }

    void GPUDrivenRenderer::recordShadowPasses(vk::CommandBuffer cmd, bool hasMeshObjects, bool hasTerrainTiles)
    {
        // VK-1380: only the main view draws shadow pages. A render texture records a command buffer of its own, and the
        // shadow system has one set of secondaries: resetting them while the main view's submission is still pending
        // lost the device. The scene draws of a render texture sample the pages of the last main view.
        if (GPUDrivenRenderer::isThreadLocalRTTContext()) return;

        if (!shadowSystem || !shadowSystem->isShadowsEnabled()) return;

        // Early exit: skip entire shadow pipeline when no active shadow views exist. Listed pages stay dirty.
        if (shadowSystem->getActiveShadowViewCount() == 0) return;

        shadowSystem->uploadToGPU(cmd);

        shadow::ShadowPassParams shadowParams{};
        // A4: per-section occupancy so the legacy shadow loop skips empty sections. Kept alive for
        // the whole recordShadowPass call below (same scope as shadowParams).
        std::vector<uint8_t> shadowSectionOccupancy;
        if (hasMeshObjects && meshShaderPipeline && boneMatrixManager && batchManager)
        {
            shadowParams.perDrawDataDescSet = meshShaderPipeline->getPerDrawDataDescriptorSet();
            shadowParams.meshletDataDescSet = meshShaderPipeline->getMeshletDataDescriptorSet();
            shadowParams.vertexDataDescSet = meshShaderPipeline->getVertexDataDescriptorSet();
            shadowParams.boneMatrixDescSet = boneMatrixManager->getDescriptorSet();
            shadowParams.cameraDescSet = shadowSystem->getShadowCameraDescSet();
            shadowParams.drawCommandBuffer = batchManager->getCombinedDrawCommandBuffer();
            shadowParams.drawCountBuffer = batchManager->getCombinedDrawCountBuffer();
            shadowParams.batchCount = batchManager->getBatchCount();
            shadowParams.commandsPerSection = batchManager->getCommandsPerSection();
            shadowParams.shaderGroupCount = batchManager->getShaderGroupCount();
            shadowParams.transparentGroupIndex = SHADER_GROUP_TRANSPARENT;
            shadowParams.drawCountStructSize = sizeof(BatchDrawStats);

            const uint32_t sgCount = batchManager->getShaderGroupCount();
            const uint32_t bCount = batchManager->getBatchCount();
            shadowSectionOccupancy.resize(static_cast<size_t>(bCount) * sgCount, 0);
            for (uint32_t batch = 0; batch < bCount; ++batch)
                for (uint32_t sg = 0; sg < sgCount; ++sg)
                    shadowSectionOccupancy[batch * sgCount + sg] =
                        batchManager->sectionHasCandidates(batch, sg) ? 1 : 0;
            shadowParams.sectionOccupancy = &shadowSectionOccupancy;

            // B1: when the page-binned cull filled the bins this frame, hand the recorder the bin buffers
            // + draw descriptor set. Directional bin pages draw from these; everything else (and any
            // overflow-fallback page) still uses the legacy fields above. The question is the same one that
            // decided about the cull: without it the bins hold the draws of an earlier frame (VK-1981).
            if (shadowBinCullReady())
            {
                shadowParams.shadowCullEnabled = true;
                shadowParams.binPerDrawDataDescSet = shadowPageBinner->getDrawDescriptorSet();
                shadowParams.binCommandBuffer = shadowPageBinner->getBinCommandBuffer();
                shadowParams.binCountBuffer = shadowPageBinner->getBinCountBuffer();
                shadowParams.binCapacity = shadowPageBinner->getBinCapacity();
            }
        }

        shadow::TerrainShadowPassParams terrainShadowParams{};
        shadow::TerrainShadowPassParams* terrainShadowParamsPtr = nullptr;

        if (terrain.castShadows && hasTerrainTiles && terrain.pipeline && terrain.meshBuffer &&
            terrain.meshBuffer->isInitialized() && terrain.pipeline->getCurrentTileCount() > 0)
        {
            vk::DescriptorSet terrainDataSet = terrain.pipeline->getTerrainDataDescriptorSet();
            vk::DescriptorSet terrainMeshletSet = terrain.pipeline->getTerrainMeshletDescriptorSet();
            vk::DescriptorSet terrainVertexSet = terrain.pipeline->getTerrainVertexDescriptorSet();

            if (terrainDataSet && terrainMeshletSet && terrainVertexSet)
            {
                terrainShadowParams.terrainDataDescSet = terrainDataSet;
                terrainShadowParams.terrainMeshletDescSet = terrainMeshletSet;
                terrainShadowParams.terrainVertexDescSet = terrainVertexSet;
                terrainShadowParams.tileCount = terrain.pipeline->getCurrentTileCount();
                terrainShadowParamsPtr = &terrainShadowParams;
            }
        }

        shadowSystem->recordShadowPass(cmd, shadowParams, terrainShadowParamsPtr);
    }

    void GPUDrivenRenderer::updateLightCullingState(vk::CommandBuffer cmd)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        uint32_t pointCount = static_cast<uint32_t>(registry.view<components::PointLightComponent>().size());
        uint32_t spotCount = static_cast<uint32_t>(registry.view<components::SpotLightComponent>().size());
        lightCulling.totalSceneLights = pointCount + spotCount;

        if (lightCulling.useBVH && !lightCulling.visibleLightIds.empty())
            lightCulling.lightsAfterBVHCull = std::min(static_cast<uint32_t>(lightCulling.visibleLightIds.size()), lightCulling.totalSceneLights);
        else
            lightCulling.lightsAfterBVHCull = lightCulling.totalSceneLights;

        // The readback counts an earlier frame, so it may still hold lights that are gone.
        if (lightCulling.useOcclusion && lightCulling.hasPrevFrameOcclusionData)
            lightCulling.lightsAfterHiZCull = std::min(lightCulling.lightsAfterHiZCull, lightCulling.lightsAfterBVHCull);
        else
            lightCulling.lightsAfterHiZCull = lightCulling.lightsAfterBVHCull;

        // Once per frame, for the main view, which alone draws the pages (recordShadowPasses). The render textures come
        // first in the frame: beginFrame would take a light's movement there and leave nothing to draw (VK-1981).
        if (!GPUDrivenRenderer::isThreadLocalRTTContext() && shadowSystem && shadowSystem->isInitialized())
        {
            // When RT directional shadows produced a mask last frame, the fragment shaders
            // override the directional VSM clipmap full-screen — so skip rendering its
            // (unsampled) pages this frame. Gate on the runtime flag (true only when RT
            // actually ran), not the rtShadowEnabled setting, so we never drop shadows while
            // RT is enabled-but-not-yet-ready.
            shadowSystem->setDirectionalRTOverrideActive(
                lightBufferManager && lightBufferManager->getRTShadowActive());

            // A1: refresh dynamic shadow-caster bounds from resolved object data (mergedBuffer is
            // current here — updateScene ran before dispatchCompute) so determineDynamicPages marks
            // only overlapped pages inside the beginFrame call below.
            gatherDynamicShadowCasterBounds();

            std::unordered_set<uint32_t> shadowVisibleLights;
            bool hasShadowFilter = false;
            collectShadowVisibleLights(shadowVisibleLights, hasShadowFilter);

            if (hasShadowFilter && !shadowVisibleLights.empty())
                shadowSystem->beginFrame(cachedCamera.view, cachedCamera.projection,
                                          cachedCamera.nearPlane, cachedCamera.farPlane, &shadowVisibleLights);
            else
                shadowSystem->beginFrame(cachedCamera.view, cachedCamera.projection,
                                          cachedCamera.nearPlane, cachedCamera.farPlane);
        }

        if (lightBufferManager)
        {
            if (lightCulling.useBVH && !lightCulling.visibleLightIds.empty())
                lightBufferManager->updateFromScene(lightCulling.visibleLightIds);
            else
                lightBufferManager->updateFromScene();
            lightBufferManager->uploadToGPU(cmd);
        }
    }

    void GPUDrivenRenderer::gatherDynamicShadowCasterBounds()
    {
        if (!shadowSystem) return;
        auto& dst = shadowSystem->mutableDynamicCasterBounds();
        dst.clear();
        if (!mergedBuffer) return;

        const auto& objects = mergedBuffer->getCPUObjectData();
        const auto& instanceXf = mergedBuffer->getCPUInstanceTransforms();

        // A dynamic caster = a shadow-casting object whose shadow is NOT cacheable-static. Skip
        // static (ShadowStatic) casters, terrain, and the non-opaque groups the shadow pass never
        // draws. Over-inclusion would only mark a few extra pages dynamic; under-inclusion would
        // drop a caster's dynamic shadow, so err toward including.
        constexpr uint32_t kSkipMask = ObjectFlags::ShadowStatic | ObjectFlags::TerrainTile |
                                       ObjectFlags::Translucent | ObjectFlags::AdditiveBlend |
                                       ObjectFlags::MultiplyBlend;

        auto consider = [&](uint32_t i)
        {
            if (i >= objects.size()) return;
            const auto& obj = objects[i];
            if (obj.flags & kSkipMask) return;
            if (obj.availableLODMask == 0) return; // VK-1897: a slot whose submesh is still streaming draws nothing

            const glm::vec3 localMin(obj.aabbMin);
            const glm::vec3 localMax(obj.aabbMax);

            if (obj.flags & ObjectFlags::Instanced)
            {
                uint32_t instanceCount = 0;
                std::memcpy(&instanceCount, &obj.aabbMax.w, sizeof(uint32_t)); // aabbMax.w is a uint, not float
                uint32_t instanceOffset = obj.instanceData.w;
                if (instanceCount > 1 &&
                    static_cast<size_t>(instanceOffset) + instanceCount <= instanceXf.size())
                {
                    for (uint32_t k = 0; k < instanceCount; ++k)
                        dst.push_back({localMin, localMax, instanceXf[instanceOffset + k].modelMatrix});
                    return;
                }
            }
            dst.push_back({localMin, localMax, obj.modelMatrix});
        };

        const uint32_t count = mergedBuffer->getObjectCount();
        for (uint32_t i = 0; i < count; ++i)
            consider(i);
    }

    bool GPUDrivenRenderer::shadowBinCullReady() const
    {
        if (!shadowPageBinner || !shadowPageBinner->isInitialized()) return false;
        if (!shadowSystem || !shadowSystem->isShadowBinActive()) return false;
        if (shadowSystem->getActiveShadowViewCount() == 0) return false; // recordShadowPasses draws nothing then
        if (!mergedBuffer || stats.totalObjects == 0) return false;
        // Never bin in an RTT pre-pass (the shadow pass itself is skipped there — see the RTT guard
        // in recordShadowPasses); binning would waste work and read a per-RTT camera.
        if (GPUDrivenRenderer::getThreadLocalCullDescriptorSet() != nullptr) return false;
        return !shadowSystem->getShadowBinViews().empty();
    }

    void GPUDrivenRenderer::prepareShadowBinCull(vk::CommandBuffer cmd)
    {
        if (!shadowBinCullReady()) return;

        shadowPageBinner->advanceStagingFrame();

        // B2: one GPU view per binned view (directional level / spot / point face).
        const auto& binViews = shadowSystem->getShadowBinViews();
        std::vector<ShadowLevelData> levels;
        levels.reserve(binViews.size());
        for (const auto& v : binViews)
        {
            ShadowLevelData ld{};
            ld.viewProjection = v.viewProjection;
            ld.bias = glm::vec4(v.depthBias, v.slopeBias, v.normalBias, v.lodBias); // .w = B3 per-view LOD bias
            ld.gridInfo = glm::uvec4(v.pagesX, v.pagesY, v.pageBaseOffset, 0u);
            levels.push_back(ld);
        }

        shadowPageBinner->updateFrameData(levels, shadowSystem->getShadowBinPageBase());
        // SAME handles the main cull binds (GPUDrivenRendererScene.cpp updateDescriptors) — the bin
        // cull must see exactly the objects/activeIndices the main cull did (anti-desync).
        shadowPageBinner->updateComputeDescriptors(
            mergedBuffer->getObjectBuffer(), cameraBuffer->getBuffer(),
            mergedBuffer->getInstanceTransformBuffer(), mergedBuffer->getActiveIndexBuffer());

        shadowPageBinner->recordReset(cmd);
        shadowPageBinner->recordUpload(cmd); // rides the caller's transfer->compute barrier
    }

    void GPUDrivenRenderer::dispatchShadowBinCull(vk::CommandBuffer cmd)
    {
        if (!shadowBinCullReady()) return;

        uint32_t flags = 0;
        flags |= 1u; // distance cull on (shadows respect category max-distance)
        // bit1 occlusion stays off in B1/B2 (camera Hi-Z is wrong for shadow views; B3 adds shadow Hi-Z)
        if (culling.lodSelectionEnabled) flags |= 4u;

        shadowPageBinner->dispatch(cmd, stats.totalObjects,
                                   static_cast<uint32_t>(shadowSystem->getShadowBinViews().size()), flags);
        shadowPageBinner->recordPostBarrier(cmd);
    }

    void GPUDrivenRenderer::dispatchVolumetricFog(vk::CommandBuffer cmd, bool sunShadowsValid)
    {
        if (!volumetricPipeline || !volumetricPipeline->isEnabled()) return;

        const vk::DescriptorSet shadowDataSet = shadowSystem ? shadowSystem->getShadowDataDescSet() : vk::DescriptorSet{};
        const vk::DescriptorSet shadowTextureSet = shadowSystem ? shadowSystem->getShadowTextureDescSet() : vk::DescriptorSet{};

        // VK-1805: update() swaps the temporal history and advances the jitter, so it only runs for a
        // frame that really integrates the volume.
        if (!volumetricPipeline->canIntegrate(shadowDataSet, shadowTextureSet)) return;

        const auto& camData = cameraBuffer->getData();
        glm::mat4 viewProj = camData.projection * camData.view;
        glm::mat4 invViewProj = glm::inverse(viewProj);
        volumetricPipeline->update(viewProj, invViewProj,
                                   glm::vec3(camData.cameraPosition),
                                   cachedCamera.nearPlane, cachedCamera.farPlane,
                                   cachedVolumetricSettings,
                                   sunShadowsValid, shaderTime);
        // Update fog volumes from scene before dispatch
        if (fogVolumeBufferManager && fogVolumeBufferManager->isInitialized())
        {
            fogVolumeBufferManager->updateFromScene();
            fogVolumeBufferManager->uploadToGPU(cmd);
        }

        volumetricPipeline->dispatch(cmd,
                                     clusterGridManager->getDescriptorSet(),
                                     lightBufferManager->getDescriptorSet(),
                                     lightCullingPipeline->getDescriptorSet(),
                                     shadowDataSet,
                                     shadowTextureSet,
                                     fogVolumeBufferManager ? fogVolumeBufferManager->getDescriptorSet() : vk::DescriptorSet{},
                                     (giCascadeManager && giCascadeManager->getProbeStorage()
                                         && giCascadeManager->getProbeStorage()->isInitialized())
                                         ? giCascadeManager->getProbeStorage()->getComputeSamplingDescSet()
                                         : vk::DescriptorSet{});
    }

    void GPUDrivenRenderer::dispatchFogWithoutGeometry(vk::CommandBuffer cmd, bool runLightCulling)
    {
        // The light buffers were uploaded by updateLightCullingState just before the caller's early return.
        // What the inject pass still needs is the per-cluster light lists.
        vk::MemoryBarrier memBarrier{
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                            vk::DependencyFlags{}, 1, &memBarrier, 0, nullptr, 0, nullptr);

        if (runLightCulling && lightCullingPipeline && lightBufferManager)
        {
            lightCullingPipeline->dispatch(cmd, cameraBuffer->getData().view,
                                           lightBufferManager->getPointLightCount(),
                                           lightBufferManager->getSpotLightCount());
        }

        // Nothing casts a shadow, so the sun stays unshadowed in the fog.
        dispatchVolumetricFog(cmd, false);
    }

    void GPUDrivenRenderer::dispatchCompute(vk::CommandBuffer cmd, uint32_t imageIndex)
    {
        // VK-1398: record the image index of this submission for per-image RT-mask ring binding.
        currentImageIndex = imageIndex;
        if (!initialized || !enabled) return;

        // Lazy-init profiler if RT shadow pipeline exists (or will be created this frame).
        if (!rtShadowProfiler && rtShadowEnabled && accelStructManager && accelStructManager->isInitialized())
        {
            rtShadowProfiler = std::make_unique<raytracing::RTShadowProfiler>();
            rtShadowProfiler->init(device);
        }

        // Reset profiler query pool before any timestamp writes (matches dispatchGraphicsCompute path).
        if (rtShadowProfiler && rtShadowProfiler->isValid())
        {
            uint32_t profilerFI = imageIndex % core::MAX_FRAMES_IN_FLIGHT;
            rtShadowProfiler->resetFrame(cmd, profilerFI);
        }

        // A7: lazy-init the acceleration structures here too (the async path does it in
        // dispatchGraphicsCompute). Without this the sync path never creates the manager, so
        // buildAccelerationStructures below would no-op and RT shadows would stay dead.
        initAccelerationStructures();

        if (mergedBuffer) mergedBuffer->flushPendingTransfers();
        if (meshletBuffer) meshletBuffer->flushPendingTransfers();
        if (terrain.meshBuffer) terrain.meshBuffer->flushPendingTransfers();

        // The copies below overwrite buffers that the previous submission may still read.
        render::common::orderUploadsAfterReads(cmd, render::common::sceneReaderStages);
        batchManager->resetAllBatches(cmd);
        if (meshShaderPipeline) meshShaderPipeline->resetStats(cmd);
        // VK-1809: per-frame terrain counters, reset by the main view only. Render-texture and probe views
        // also come through here but submit earlier in the frame, so this clears what they added and Culling
        // Stats shows the main view. Before the early return below, so a frame without terrain reads 0.
        if (terrain.pipeline && !GPUDrivenRenderer::isThreadLocalRTTContext()) terrain.pipeline->resetStats(cmd);

        updateLightCullingState(cmd);

        bool hasMeshObjects = stats.totalObjects > 0;
        bool hasTerrainTiles = terrain.renderingEnabled && terrain.pipeline &&
                               terrain.pipeline->getCurrentTileCount() > 0;

        // VK-1805: the fog volume is integrated in every main-view frame that has fog on, with or without
        // geometry. The bare early return below used to skip it, while the composite pass still ran and
        // applied a volume that had never been filled (the whole viewport turned black).
        const volumetric::FogComputePlan fogPlan = volumetric::planFogCompute(
            isVolumetricFogEnabled(), hasMeshObjects || hasTerrainTiles,
            GPUDrivenRenderer::isThreadLocalRTTContext());

        if (!hasMeshObjects && !hasTerrainTiles)
        {
            emptyAccelerationStructure(cmd, imageIndex);
            recordShadowPasses(cmd, false, false); // clears the pages of what is gone
            if (fogPlan.mode == volumetric::FogComputeMode::FogOnly)
            {
                dispatchFogWithoutGeometry(cmd, true);
                dispatchGIProbeUpdate(cmd); // the fog samples the probes, so the light of a deleted mesh must fade
            }
            return;
        }

        if (hasMeshObjects)
        {
            mergedBuffer->uploadObjects(cmd);
            if (mergedBuffer->getInstanceCount() > 0)
                mergedBuffer->uploadInstances(cmd);
        }

        if (boneMatrixManager) boneMatrixManager->uploadToGPU(cmd);
        buildAndDispatchLightOcclusion(cmd);

        // B1: stage + reset the shadow bins before the barrier so the cull sees zeroed counts.
        prepareShadowBinCull(cmd);

        vk::MemoryBarrier memBarrier{
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                            vk::DependencyFlags{}, 1, &memBarrier, 0, nullptr, 0, nullptr);

        // A7: build BLAS/TLAS on the sync path too (mirrors dispatchGraphicsCompute). Runs after the
        // transfer->compute barrier so vertex/index/object uploads are visible to the AS build.
        buildAccelerationStructures(cmd, imageIndex);

        if (lightCullingPipeline && lightBufferManager)
        {
            lightCullingPipeline->dispatch(cmd, cameraBuffer->getData().view,
                                           lightBufferManager->getPointLightCount(),
                                           lightBufferManager->getSpotLightCount());
        }

        {
            vk::DescriptorSet pickedCullSet = GPUDrivenRenderer::getThreadLocalCullDescriptorSet();
            if (pickedCullSet)
            {
                cullPipeline->dispatchWithSet(cmd, stats.totalObjects, pickedCullSet);
            }
            else
            {
                cullPipeline->dispatch(cmd, stats.totalObjects);
            }
        }
        // B1: cull into the shadow bins right after the main cull (same objectCount + activeIndices).
        dispatchShadowBinCull(cmd);
        batchManager->insertBarriersAfterCompute(cmd);
        recordShadowPasses(cmd, hasMeshObjects, hasTerrainTiles);

        if (vegetation.grassInitialized && vegetation.grassRenderingEnabled)
            dispatchGrassCompute(cmd, vegetation.cachedVisibleTiles);

        // Not in a render-texture pre-pass (VK-1805): it shares the main camera's buffer, so it integrated
        // the main view's volume a second time and swapped the temporal history twice per frame.
        if (fogPlan.mode == volumetric::FogComputeMode::WithGeometry)
            dispatchVolumetricFog(cmd, fogPlan.sunShadowsValid);
        dispatchGIProbeUpdate(cmd);
    }
}
