#include "GPUDrivenRenderer.hpp"
#include "CullingStatsReadback.hpp"
#include "SelectionMaskPipeline.hpp"
#include "../occlusion/HiZBuffer.hpp"
// VK-1443: full manager types (forward-declared in GPUDrivenRenderer.hpp) constructed /
// dereferenced in this TU's init + query paths.
#include "../occlusion/LightOcclusionCulling.hpp"
#include "../volumetric/FogVolumeBufferManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "print/Log.hpp"

namespace render::gpudriven
{
    void GPUDrivenRenderer::setDefaultTexture(vk::ImageView view, vk::Sampler sampler)
    {
        if (!initialized || !bindlessTextures)
        {
            return;
        }

        bindlessTextures->setDefaultTexture(view, sampler);
    }

    uint32_t GPUDrivenRenderer::getMergedVertexCount() const
    {
        return mergedBuffer ? mergedBuffer->getTotalVertexCount() : 0;
    }

    uint32_t GPUDrivenRenderer::getMergedIndexCount() const
    {
        return mergedBuffer ? mergedBuffer->getTotalIndexCount() : 0;
    }

    uint32_t GPUDrivenRenderer::getRegisteredMeshCount() const
    {
        return mergedBuffer ? static_cast<uint32_t>(mergedBuffer->getRegisteredMeshes().size()) : 0;
    }

    uint32_t GPUDrivenRenderer::getRegisteredTextureCount() const
    {
        return bindlessTextures ? bindlessTextures->getRegisteredTextureCount() : 0;
    }

    uint32_t GPUDrivenRenderer::getBatchCount() const
    {
        return batchManager ? batchManager->getBatchCount() : 0;
    }

    uint32_t GPUDrivenRenderer::getCommandsPerBatch() const
    {
        return batchManager ? batchManager->getCommandsPerBatch() : 0;
    }

    uint32_t GPUDrivenRenderer::getTotalCapacity() const
    {
        return batchManager ? batchManager->getTotalCapacity() : 0;
    }

    uint64_t GPUDrivenRenderer::getDrawCommandBufferSize() const
    {
        return batchManager ? batchManager->getCombinedDrawCommandBufferSize() : 0;
    }

    uint64_t GPUDrivenRenderer::getDrawCountBufferSize() const
    {
        return batchManager ? batchManager->getCombinedDrawCountBufferSize() : 0;
    }

    uint64_t GPUDrivenRenderer::getPerDrawDataBufferSize() const
    {
        return batchManager ? batchManager->getCombinedPerDrawDataBufferSize() : 0;
    }

    uint64_t GPUDrivenRenderer::getTotalMemoryUsage() const
    {
        if (!batchManager) return 0;
        return batchManager->getCombinedDrawCommandBufferSize() +
            batchManager->getCombinedDrawCountBufferSize() +
            batchManager->getCombinedPerDrawDataBufferSize();
    }

    void GPUDrivenRenderer::recordCullingStatsReadback(vk::CommandBuffer cmd, uint32_t imageIndex)
    {
        // VK-1813: the main view's counters only. A render-texture view resets and adds to the same buffers
        // earlier in the frame, and the main view clears them again before its own work.
        if (!initialized || !enabled || !cullingStatsReadback || !batchManager || isThreadLocalRTTContext())
        {
            return;
        }

        CullingStatsSources sources;
        sources.meshletStats = meshShaderPipeline ? meshShaderPipeline->getStatsBuffer() : vk::Buffer{};
        sources.terrainStats = terrain.pipeline ? terrain.pipeline->getStatsBuffer() : vk::Buffer{};
        sources.batchDrawStats = batchManager->getCombinedDrawCountBuffer();
        sources.batchDrawStatsBytes = batchManager->getCombinedDrawCountBufferSize();
        cullingStatsReadback->record(cmd, imageIndex % core::MAX_FRAMES_IN_FLIGHT, sources);
    }

    void GPUDrivenRenderer::onCullingStatsFenceWaited(uint32_t slot)
    {
        if (cullingStatsReadback)
        {
            cullingStatsReadback->onFenceWaited(slot);
        }
    }

    CullingStatsSnapshot GPUDrivenRenderer::getCullingStatsSnapshot() const
    {
        return cullingStatsReadback ? cullingStatsReadback->latest() : CullingStatsSnapshot{};
    }

    const TerrainDrawCanary* GPUDrivenRenderer::getTerrainDrawCanary() const
    {
        return terrain.pipeline ? &terrain.pipeline->getDrawCanary() : nullptr;
    }

    void GPUDrivenRenderer::setVisibleLightsFromBVH(const std::vector<uint32_t>& visibleLights)
    {
        lightCulling.visibleLightIds.clear();
        lightCulling.visibleLightIds.insert(visibleLights.begin(), visibleLights.end());
        lightCulling.useBVH = true;
    }

    void GPUDrivenRenderer::clearVisibleLights()
    {
        lightCulling.visibleLightIds.clear();
        lightCulling.useBVH = false;
    }

    void GPUDrivenRenderer::setWireframeMode(bool enabled)
    {
        if (wireframeMode == enabled) return;
        wireframeMode = enabled;

        device.getLogicalDevice().waitIdle();

        vk::DescriptorSetLayout giLayout{};
        if (giCascadeManager && giCascadeManager->getProbeStorage())
            giLayout = giCascadeManager->getProbeStorage()->getSamplingLayout();

        vk::DescriptorSetLayout causticLayout{};
        if (water.causticsResources && water.causticsResources->isInitialized())
            causticLayout = water.causticsResources->getDescriptorSetLayout();

        // Recreate scene mesh pipelines
        if (meshShaderPipeline)
        {
            meshShaderPipeline->setWireframeMode(enabled);

            MeshPipelineInitInfo pipelineInfo{
                .iblLayout = cachedIBLLayout,
                .bindlessTextureLayout = bindlessTextures->getDescriptorSetLayout(),
                .boneMatrixLayout = boneMatrixManager->getDescriptorSetLayout(),
                .lightDataLayout = lightBufferManager->getDescriptorSetLayout(),
                .clusterGridLayout = clusterGridManager->getDescriptorSetLayout(),
                .cullingOutputLayout = lightCullingPipeline->getDescriptorSetLayout(),
                .shadowDataLayout = shadowSystem->getShadowDataLayout(),
                .shadowTextureLayout = shadowSystem->getShadowTextureLayout(),
                .giProbeDataLayout = giLayout,
                .causticLayout = causticLayout,
                .worldMaskLayout = currentWorldMaskLayout(),
                .selectionCoverageLayout = selectionMaskPipeline ? selectionMaskPipeline->getDescriptorSetLayout() : vk::DescriptorSetLayout{},
                .colorAttachmentFormats = cachedColorFormats,
                .depthAttachmentFormat = cachedDepthFormat
            };

            meshShaderPipeline->recreate(pipelineInfo);

            if (transparentMeshShaderPipeline)
            {
                transparentMeshShaderPipeline->setWireframeMode(enabled);
                pipelineInfo.transparentMode = true;
                transparentMeshShaderPipeline->recreate(pipelineInfo);
            }

            if (wboitMeshShaderPipeline && !cachedWBOITColorFormats.empty())
            {
                wboitMeshShaderPipeline->setWireframeMode(enabled);
                pipelineInfo.transparentMode = false;
                pipelineInfo.colorAttachmentFormats = cachedWBOITColorFormats;
                pipelineInfo.depthAttachmentFormat = cachedWBOITDepthFormat;
                pipelineInfo.wboitMode = true;
                wboitMeshShaderPipeline->recreate(pipelineInfo);
            }
        }

        // Recreate terrain pipeline
        if (terrain.pipeline)
        {
            terrain.pipeline->setWireframeMode(enabled);
            terrain.pipeline->recreate(cachedIBLLayout,
                                       bindlessTextures->getDescriptorSetLayout(),
                                       meshShaderPipeline->getMeshletDataLayout(),
                                       meshShaderPipeline->getVertexDataLayout(),
                                       lightBufferManager->getDescriptorSetLayout(),
                                       clusterGridManager->getDescriptorSetLayout(),
                                       lightCullingPipeline->getDescriptorSetLayout(),
                                       shadowSystem->getShadowDataLayout(),
                                       shadowSystem->getShadowTextureLayout(),
                                       cachedColorFormats, cachedDepthFormat);
        }

        // Recreate water pipeline
        if (water.pipeline)
        {
            water.pipeline->setWireframeMode(enabled);

            vk::DescriptorSetLayout oceanLayout{};
            if (water.multiBandOceanLayout)
                oceanLayout = water.multiBandOceanLayout;

            vk::DescriptorSetLayout refractionLayout{};
            if (water.refractionResources && water.refractionResources->isInitialized())
                refractionLayout = water.refractionResources->getDescriptorSetLayout();

            water.pipeline->recreate({
                cachedIBLLayout,
                lightBufferManager->getDescriptorSetLayout(),
                clusterGridManager->getDescriptorSetLayout(),
                lightCullingPipeline->getDescriptorSetLayout(),
                shadowSystem->getShadowDataLayout(),
                shadowSystem->getShadowTextureLayout(),
                oceanLayout,
                refractionLayout,
                cachedColorFormats,
                cachedDepthFormat
            });
        }
    }

    void GPUDrivenRenderer::setDeletionQueue(core::DeferredDeletionQueue* queue)
    {
        if (textureStreamManager)
        {
            textureStreamManager->setDeletionQueue(queue);
        }
    }

    void GPUDrivenRenderer::initLightOcclusionCulling(occlusion::HiZBuffer* hiZBuffer)
    {
        if (!hiZBuffer)
        {
            vfLogWarning("GPUDrivenRenderer: Cannot init light occlusion culling - HiZBuffer is null");
            return;
        }

        lightOcclusionCulling = std::make_unique<occlusion::LightOcclusionCulling>(device, swapChain);
        lightOcclusionCulling->init(hiZBuffer);
        lightCulling.useOcclusion = true;

    }

    void GPUDrivenRenderer::readBackLightOcclusionResults()
    {
        if (!lightCulling.useOcclusion || !lightOcclusionCulling || !lightOcclusionCulling->isInitialized())
        {
            return;
        }

        lightOcclusionCulling->markResultsReady();

        const auto& visibleLights = lightOcclusionCulling->getVisibleLightIds();

        lightCulling.prevFrameOccludedLights = lightOcclusionCulling->getOccludedLightIds();
        lightCulling.hasPrevFrameOcclusionData = true;

        lightCulling.lightsAfterHiZCull = static_cast<uint32_t>(visibleLights.size());
    }

    uint32_t GPUDrivenRenderer::getTotalSceneLights() const
    {
        return lightCulling.totalSceneLights;
    }

    uint32_t GPUDrivenRenderer::getLightsAfterBVHCull() const
    {
        return lightCulling.lightsAfterBVHCull;
    }

    uint32_t GPUDrivenRenderer::getLightsAfterHiZCull() const
    {
        return lightCulling.lightsAfterHiZCull;
    }

    void GPUDrivenRenderer::initVolumetricFog(::postprocess::VolumetricQuality quality)
    {
        if (!initialized || !clusterGridManager || !lightBufferManager || !lightCullingPipeline)
        {
            vfLogWarning("GPUDrivenRenderer: Cannot init volumetric fog - lighting subsystems not ready");
            return;
        }
        // VK-1654: the inject pass samples the sun's VSM clipmap (light shafts), so sets 4/5 are part of
        // its pipeline layout and must exist.
        if (!shadowSystem || !shadowSystem->getShadowDataLayout() || !shadowSystem->getShadowTextureLayout())
        {
            vfLogWarning("GPUDrivenRenderer: Cannot init volumetric fog - shadow system not ready");
            return;
        }

        if (volumetricPipeline)
        {
            volumetricPipeline->cleanup();
            volumetricPipeline.reset();
        }

        auto volQuality = static_cast<volumetric::VolumetricQuality>(static_cast<uint8_t>(quality));

        if (!fogVolumeBufferManager)
        {
            fogVolumeBufferManager = std::make_unique<volumetric::FogVolumeBufferManager>(device);
            fogVolumeBufferManager->init();
        }

        volumetricPipeline = std::make_unique<volumetric::VolumetricPipeline>(device);
        volumetricPipeline->init(
            volQuality,
            clusterGridManager->getDescriptorSetLayout(),
            lightBufferManager->getDescriptorSetLayout(),
            lightCullingPipeline->getDescriptorSetLayout(),
            shadowSystem ? shadowSystem->getShadowDataLayout() : vk::DescriptorSetLayout{},
            shadowSystem ? shadowSystem->getShadowTextureLayout() : vk::DescriptorSetLayout{},
            fogVolumeBufferManager->getDescriptorSetLayout(),
            (giCascadeManager && giCascadeManager->getProbeStorage())
                ? giCascadeManager->getProbeStorage()->getComputeSamplingLayout()
                : vk::DescriptorSetLayout{});

    }

    void GPUDrivenRenderer::setVolumetricFogEnabled(bool value)
    {
        if (volumetricPipeline)
            volumetricPipeline->setEnabled(value);
    }

    bool GPUDrivenRenderer::isVolumetricFogEnabled() const
    {
        return volumetricPipeline && volumetricPipeline->isEnabled();
    }

    void GPUDrivenRenderer::updateVolumetricSettings(const ::postprocess::VolumetricFogSettings& settings)
    {
        cachedVolumetricSettings = settings;
    }
}
