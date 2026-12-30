#include "TerrainMeshShaderPipeline.hpp"
#include "TerrainMeshBuffer.hpp"
#include "../GPUDrivenRenderer.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/SwapChain.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../common/UniformBufferUpdate.hpp"
#include "print/Log.hpp"
#include "terrain/TerrainMaterialTypes.hpp"
#include <array>
#include <cstddef>

namespace render::gpudriven
{
    void TerrainMeshShaderPipeline::updateTileData(const std::vector<TerrainTileGPUData>& tiles)
    {
        if (tiles.empty())
        {
            currentTileCount = 0;
            return;
        }

        if (tiles.size() > maxTileCount)
        {
            vfLogWarning("TerrainMeshShaderPipeline: Tile count {} exceeds max {}, truncating",
                          tiles.size(), maxTileCount);
        }

        currentTileCount = static_cast<uint32_t>(std::min(tiles.size(), static_cast<size_t>(maxTileCount)));
        tileData.assign(tiles.begin(), tiles.begin() + currentTileCount);
        tileDataDirty = true;
    }

    void TerrainMeshShaderPipeline::updateWeightMapDescriptor(vk::Buffer weightMapBuffer,
                                                              vk::Buffer heightFieldBuffer)
    {
        if (!initialized || !weightMapDescriptorSet || !weightMapBuffer) return;

        vk::Device vkDevice = device.getLogicalDevice();

        std::array<vk::DescriptorBufferInfo, 2> bufferInfos{};
        bufferInfos[0].buffer = weightMapBuffer;
        bufferInfos[0].offset = 0;
        bufferInfos[0].range = VK_WHOLE_SIZE;

        // VK-1620 binding 3. When the world-height plane is off TerrainMeshBuffer never created the
        // heightfield arena, so the weight-map buffer stands in: the binding exists in the layout
        // unconditionally, but the bake shader only declares and reads it under
        // TERRAIN_RVT_WORLD_HEIGHT. A bound-but-unused descriptor is legal; a null one is not, and
        // this layout is created without ePartiallyBound.
        bufferInfos[1].buffer = heightFieldBuffer ? heightFieldBuffer : weightMapBuffer;
        bufferInfos[1].offset = 0;
        bufferInfos[1].range = VK_WHOLE_SIZE;

        std::array<vk::WriteDescriptorSet, 2> writes{};
        writes[0].dstSet = weightMapDescriptorSet;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
        writes[0].pBufferInfo = &bufferInfos[0];

        writes[1].dstSet = weightMapDescriptorSet;
        writes[1].dstBinding = 3;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
        writes[1].pBufferInfo = &bufferInfos[1];

        vkDevice.updateDescriptorSets(writes, {});
    }

    void TerrainMeshShaderPipeline::updateTerrainLayerInfo(const std::vector<TerrainLayerGPUData>& layers)
    {
        if (layers.empty())
            std::fill(layerInfo.begin(), layerInfo.end(), TerrainLayerGPUData{});
        else
            std::copy_n(layers.begin(), std::min(layers.size(), layerInfo.size()), layerInfo.begin());
        layerInfoDirty = true;
    }

    void TerrainMeshShaderPipeline::updateTerrainAntiTiling(const TerrainAntiTilingGPUData& params)
    {
        antiTiling = params;
        antiTilingDirty = true;
    }

    void TerrainMeshShaderPipeline::recordUploads(vk::CommandBuffer cmd)
    {
        if (!tileDataBuffer) return;

        if (tileDataDirty)
        {
            render::common::recordBufferUpdate(cmd, tileDataBuffer, tileData.data(),
                                               tileData.size() * sizeof(TerrainTileGPUData),
                                               vk::PipelineStageFlagBits::eTaskShaderEXT |
                                               vk::PipelineStageFlagBits::eMeshShaderEXT |
                                               vk::PipelineStageFlagBits::eFragmentShader,
                                               vk::AccessFlagBits::eShaderRead);
            tileDataDirty = false;
        }
        if (layerInfoDirty)
        {
            render::common::recordBufferUpdate(cmd, terrainLayerBuffer, layerInfo.data(),
                                               layerInfo.size() * sizeof(TerrainLayerGPUData),
                                               vk::PipelineStageFlagBits::eFragmentShader,
                                               vk::AccessFlagBits::eShaderRead);
            layerInfoDirty = false;
        }
        if (antiTilingDirty)
        {
            render::common::recordBufferUpdate(cmd, terrainAntiTilingBuffer, &antiTiling, sizeof(antiTiling),
                                               vk::PipelineStageFlagBits::eFragmentShader,
                                               vk::AccessFlagBits::eShaderRead);
            antiTilingDirty = false;
        }
        if (parallaxDirty)
        {
            render::common::recordUniformUpdate(cmd, parallaxParamsBuffer, parallaxParams,
                                                vk::PipelineStageFlagBits::eFragmentShader);
            parallaxDirty = false;
        }
        surfaceMask.flushUploads(cmd);
        surfaceMask.recordParams(cmd);
    }

    void TerrainMeshShaderPipeline::updateSharedDescriptors(vk::DescriptorSet iblDescSet,
                                                            vk::DescriptorSet bindlessDescSet,
                                                            vk::DescriptorSet lightDataDescSet,
                                                            vk::DescriptorSet clusterGridDescSet,
                                                            vk::DescriptorSet cullingOutputDescSet,
                                                            vk::DescriptorSet shadowDataDescSet,
                                                            vk::DescriptorSet shadowTextureDescSet)
    {
        iblDescriptorSet = iblDescSet;
        bindlessDescriptorSet = bindlessDescSet;
        lightDataDescriptorSet = lightDataDescSet;
        clusterGridDescriptorSet = clusterGridDescSet;
        cullingOutputDescriptorSet = cullingOutputDescSet;
        shadowDataDescriptorSet = shadowDataDescSet;
        shadowTextureDescriptorSet = shadowTextureDescSet;
    }

    bool TerrainMeshShaderPipeline::validateDescriptorsForDispatch() const
    {
        if (rvtSampleEnabled && !rvtSampleResourcesReady)
        {
            static bool warnedRVTNotReady = false;
            if (!warnedRVTNotReady)
            {
                vfLogWarning("TerrainMeshShaderPipeline: Aborting dispatch - RVT sample resources are not ready.");
                warnedRVTNotReady = true;
            }
            return false;
        }

        const vk::DescriptorSet activeSet5 = rvtSampleEnabled ? rvtSampleDescriptorSet : emptyDescriptorSet5;
        const char* activeSet5Name = rvtSampleEnabled
            ? "rvtSampleDescriptorSet (set 5)"
            : "emptyDescriptorSet5 (set 5)";
        const std::array<std::pair<vk::DescriptorSet, const char*>, 12> descriptors = {{
            {iblDescriptorSet, "iblDescriptorSet (set 0)"},
            {terrainDataDescriptorSet, "terrainDataDescriptorSet (set 1)"},
            {bindlessDescriptorSet, "bindlessDescriptorSet (set 2)"},
            {terrainMeshletDescriptorSet, "terrainMeshletDescriptorSet (set 3)"},
            {terrainVertexDescriptorSet, "terrainVertexDescriptorSet (set 4)"},
            {activeSet5, activeSet5Name},
            {lightDataDescriptorSet, "lightDataDescriptorSet (set 6)"},
            {clusterGridDescriptorSet, "clusterGridDescriptorSet (set 7)"},
            {cullingOutputDescriptorSet, "cullingOutputDescriptorSet (set 8)"},
            {shadowDataDescriptorSet, "shadowDataDescriptorSet (set 9)"},
            {shadowTextureDescriptorSet, "shadowTextureDescriptorSet (set 10)"},
            {weightMapDescriptorSet, "weightMapDescriptorSet (set 11)"}
        }};

        static bool warnedMissing = false;
        bool hasCriticalMissing = false;

        for (const auto& [set, name] : descriptors)
        {
            if (!set)
            {
                hasCriticalMissing = true;
                if (!warnedMissing)
                {
                    vfLogWarning("TerrainMeshShaderPipeline: {} is NULL!", name);
                }
            }
        }
        warnedMissing = true;

        if (hasCriticalMissing)
        {
            static bool warnedAbort = false;
            if (!warnedAbort)
            {
                vfLogWarning("TerrainMeshShaderPipeline: Aborting dispatch - missing critical descriptor sets.");
                warnedAbort = true;
            }
        }

        return !hasCriticalMissing;
    }

    void TerrainMeshShaderPipeline::bindDescriptorSetsInBatches(
        vk::CommandBuffer cmd, const vk::DescriptorSet* currentSets, uint32_t count) const
    {
        uint32_t batchStart = 0;
        std::vector<vk::DescriptorSet> batch;
        batch.reserve(count);

        auto flushBatch = [&]() {
            if (!batch.empty())
            {
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout,
                                       batchStart, batch, {});
                batch.clear();
            }
        };

        for (uint32_t i = 0; i < count; ++i)
        {
            vk::DescriptorSet current = currentSets[i];

            if (!current)
            {
                flushBatch();
                batchStart = i + 1;
                continue;
            }

            if (batch.empty())
            {
                batchStart = i;
            }
            batch.push_back(current);
        }
        flushBatch();
    }

    TerrainPushConstants TerrainMeshShaderPipeline::buildTerrainPushConstants(
        uint32_t viewMode, float screenWidth, float screenHeight,
        float lodBias, float errorThreshold, float textureScale) const
    {
        TerrainPushConstants pc{};
        pc.tileCount = currentTileCount;

        uint32_t effectiveViewMode = viewMode;
        if (frustumCullingEnabled) effectiveViewMode |= TERRAIN_CULL_FRUSTUM_BIT;
        if (meshletCullingEnabled) effectiveViewMode |= TERRAIN_CULL_BACKFACE_BIT;
        if (meshletOcclusionCullingEnabled && hiZMipLevels > 0) effectiveViewMode |= TERRAIN_CULL_OCCLUSION_BIT;
        pc.viewMode = effectiveViewMode;
        pc.screenWidth = screenWidth;
        pc.screenHeight = screenHeight;
        pc.lodBias = lodBias;
        pc.errorThreshold = errorThreshold;
        pc.terrainTextureScale = textureScale;
        pc.terrainMaxDrawDistSq = terrainMaxDrawDistSq;
        pc.brushWorldPos = brushWorldPos;
        pc.brushWorldRadius = brushWorldRadius;
        pc.brushFalloff = brushFalloff;
        pc.brushShape = brushShape;
        pc.brushWorldY = brushWorldY;
        pc.hiZMipLevels = hiZMipLevels;
        pc._pad3 = 0.0f;
        // VK-1334: if this thread is recording an RTT pre-pass, the renderer published the RTT
        // view-projection through TLS so we don't have to mutate the shared `viewProjection`
        // member (which would race with a concurrent main recording on another worker).
        glm::mat4 rttVP;
        if (GPUDrivenRenderer::tryGetThreadLocalTerrainViewProjection(rttVP))
        {
            pc.viewProjection = rttVP;
        }
        else
        {
            pc.viewProjection = viewProjection;
        }
        pc.stampWidth = stampOverlayWidth;
        pc.stampHeight = stampOverlayHeight;
        pc.stampRotation = stampOverlayRotation;
        pc._padStamp = 0.0f;
        return pc;
    }

    void TerrainMeshShaderPipeline::ensureRTMaskSlot(uint32_t imageIndex)
    {
        // Lazily populate the ring slot for the image being recorded from the cached producers.
        // Only writes when dirty, so steady state issues zero descriptor writes (VK-1398).
        if (!rtMaskSet || imageIndex >= core::MAX_SWAPCHAIN_IMAGES || !rtMaskSlotDirty[imageIndex])
            return;

        if (rtShadowMaskDescriptorSet)
            rtMaskSet->copyInto(raytracing::RTShadowMaskSet::BINDING_DIRECTIONAL, rtShadowMaskDescriptorSet, imageIndex);
        if (rtSpotShadowMaskDescriptorSet)
            rtMaskSet->copyInto(raytracing::RTShadowMaskSet::BINDING_SPOT, rtSpotShadowMaskDescriptorSet, imageIndex);
        if (rtPointShadowMaskDescriptorSet)
            rtMaskSet->copyInto(raytracing::RTShadowMaskSet::BINDING_POINT, rtPointShadowMaskDescriptorSet, imageIndex);

        rtMaskSlotDirty[imageIndex] = false;
    }

    void TerrainMeshShaderPipeline::dispatch(vk::CommandBuffer cmd,
                                              uint32_t imageIndex,
                                              uint32_t viewMode,
                                              float screenWidth,
                                              float screenHeight,
                                              float lodBias,
                                              float errorThreshold,
                                              float textureScale)
    {
        if (!initialized || !graphicsPipeline || currentTileCount == 0) return;
        if (!validateDescriptorsForDispatch()) return;

        // Update stamp overlay descriptor if changed
        if (stampOverlayDirty)
        {
            vk::Device vkDevice = device.getLogicalDevice();
            if (stampOverlayBuffer)
            {
                vk::DescriptorBufferInfo stampInfo{stampOverlayBuffer, 0, VK_WHOLE_SIZE};
                vk::WriteDescriptorSet stampWrite{};
                stampWrite.dstSet = terrainDataDescriptorSet;
                stampWrite.dstBinding = 2;
                stampWrite.descriptorCount = 1;
                stampWrite.descriptorType = vk::DescriptorType::eStorageBuffer;
                stampWrite.pBufferInfo = &stampInfo;
                vkDevice.updateDescriptorSets({stampWrite}, {});
            }
            stampOverlayDirty = false;
        }

        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, graphicsPipeline);

        // Set 5 = RVT sample set when RVT active (VK-1209), else the empty placeholder.
        // Set 1 = terrain data, set 11 = weight map: the order of createTerrainGraphicsPipeline (VK-1807).
        std::vector<vk::DescriptorSet> currentSets = {
            iblDescriptorSet, terrainDataDescriptorSet, bindlessDescriptorSet,
            terrainMeshletDescriptorSet, terrainVertexDescriptorSet,
            (rvtSampleEnabled ? rvtSampleDescriptorSet : emptyDescriptorSet5),
            lightDataDescriptorSet, clusterGridDescriptorSet, cullingOutputDescriptorSet,
            shadowDataDescriptorSet, shadowTextureDescriptorSet, weightMapDescriptorSet
        };

        if (pipelineHasSet12)
        {
            if (rtMaskBound && rtMaskSet)
            {
                // Shared RT shadow mask set at set 13 (directional/spot/point in bindings 0/1/2).
                // Ringed per swapchain image (VK-1398): sync + bind the slot for this image.
                ensureRTMaskSlot(imageIndex);
                currentSets.push_back(emptyDescriptorSet5);                     // Set 12 (placeholder)
                currentSets.push_back(rtMaskSet->getDescriptorSet(imageIndex)); // Set 13 (shared mask)
            }
            else if (causticEnabled && causticDescriptorSet)
            {
                currentSets.push_back(causticDescriptorSet); // Set 12
            }
        }

        bindDescriptorSetsInBatches(cmd, currentSets.data(), static_cast<uint32_t>(currentSets.size()));

        TerrainPushConstants pushConstants = buildTerrainPushConstants(
            viewMode, screenWidth, screenHeight, lodBias, errorThreshold, textureScale);

        cmd.pushConstants(pipelineLayout,
                          vk::ShaderStageFlagBits::eTaskEXT |
                          vk::ShaderStageFlagBits::eMeshEXT |
                          vk::ShaderStageFlagBits::eFragment,
                          0, sizeof(TerrainPushConstants), &pushConstants);

        cmd.drawMeshTasksEXT(currentTileCount, 1, 1);
        render::FrameDrawStats::count(render::DrawCategory::Terrain);

        // VK-1807: the draw above can be recorded and pass validation while its task stage draws nothing:
        // the stage did not run, or it could not reach its descriptor sets (VK-1807 itself: at set 11 the
        // terrain data was invisible to the task stage). The heartbeat is written by the task shader for the
        // main view only, so render-texture draws (which also come through here, possibly from another
        // recording thread) neither feed nor mask the canary. A plain read of the mapped word is enough: it
        // only has to move eventually.
        if ((viewMode & TERRAIN_MAIN_VIEW_BIT) != 0u && statsBufferAllocation.mappedPtr)
        {
            uint32_t heartbeat = 0;
            std::memcpy(&heartbeat,
                        static_cast<const uint8_t*>(statsBufferAllocation.mappedPtr)
                            + offsetof(TerrainCullingStats, mainViewHeartbeat),
                        sizeof(heartbeat));
            if (drawCanary.onMainViewDispatch(heartbeat))
            {
                vfLogError("TerrainMeshShaderPipeline: the terrain draw was recorded for {} main-view frames but "
                           "the task stage's heartbeat never reached the stats buffer: the terrain task stage "
                           "either did not run or could not read its descriptor sets (VK-1807: the terrain data "
                           "at set 11 was invisible to it). Terrain is probably not being drawn.",
                           TerrainDrawCanary::kSilentDispatchLimit);
            }
        }
    }

    void TerrainMeshShaderPipeline::resetStats(vk::CommandBuffer cmd)
    {
        if (!statsBuffer) return;

        // VK-1809: only the counters (totalTiles .. culledByOcclusion). mainViewHeartbeat at offset 48 is the
        // VK-1807 draw canary: never reset, and dispatch() reads it from the mapped memory without a wait.
        constexpr vk::DeviceSize kCounterBytes = offsetof(TerrainCullingStats, mainViewHeartbeat);
        static_assert(kCounterBytes % 4 == 0, "vkCmdFillBuffer needs a size that is a multiple of 4");

        // One buffer serves every frame in flight, consecutive offscreen submits share no semaphore, and
        // render-texture views submit their terrain draws earlier in the frame: order every earlier task-stage
        // atomicAdd on these words before the clear (write after write).
        vk::BufferMemoryBarrier beforeClear{};
        beforeClear.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        beforeClear.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        beforeClear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        beforeClear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        beforeClear.buffer = statsBuffer;
        beforeClear.offset = 0;
        beforeClear.size = kCounterBytes;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTaskShaderEXT, vk::PipelineStageFlagBits::eTransfer,
                            {}, {}, beforeClear, {});

        cmd.fillBuffer(statsBuffer, 0, kCounterBytes, 0);

        // The clear before this frame's task-stage atomics (read-modify-write).
        vk::BufferMemoryBarrier afterClear{};
        afterClear.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        afterClear.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        afterClear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        afterClear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        afterClear.buffer = statsBuffer;
        afterClear.offset = 0;
        afterClear.size = kCounterBytes;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTaskShaderEXT,
                            {}, {}, afterClear, {});
    }
}
