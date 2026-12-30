#include "GPUDrivenRenderer.hpp"
#include "../../core/BufferUtilities.hpp" // VK-1620: destroy the RVT blend params buffer
#include "SelectionMaskPipeline.hpp" // VK-1490: complete type for the unique_ptr deleter
#include "../occlusion/DepthPrepass.hpp"
#include "../occlusion/DepthPrepassPipeline.hpp"
#include "../occlusion/HiZBuffer.hpp"
// VK-1443: these managers are now only forward-declared in GPUDrivenRenderer.hpp; the
// out-of-line ~GPUDrivenRenderer() defined in this TU instantiates each unique_ptr
// member's deleter, so every one needs its complete type here.
#include "../occlusion/LightOcclusionCulling.hpp"
#include "../volumetric/FogVolumeBufferManager.hpp"
#include "../gi/ProbeTracePipeline.hpp"
#include "../gi/ProbeUpdatePipeline.hpp"
#include "../raytracing/AccelerationStructureManager.hpp"
#include "../raytracing/RTShadowPipeline.hpp"
#include "../raytracing/RTShadowDenoiser.hpp"
#include "../raytracing/RTShadowProfiler.hpp"
#include "../raytracing/RTLayeredShadowPipeline.hpp"
#include "../raytracing/RTLayeredShadowDenoiser.hpp"
#include "../raytracing/RTShadowUpsamplePipeline.hpp"
#include "../raytracing/RTLayeredShadowUpsamplePipeline.hpp"
#include "../mesh/MeshStreamManager.hpp"
#include "terrain/TerrainRVTManager.hpp" // VK-1209: complete types for ~GPUDrivenRenderer unique_ptr members
#include "terrain/TerrainRVTBaker.hpp"
#include "../virtualtexture/svt/SVTManager.hpp"
#include "scene/ToonProfileGpuTable.hpp" // VK-1493: complete type for the unique_ptr member/deleter
#include "CullingStatsReadback.hpp" // VK-1813: complete type for the unique_ptr member/deleter
#include "../vegetation/GrassMeshShaderPipeline.hpp"
#include "../vegetation/WindSystem.hpp"
#include "../vegetation/VegetationBufferManager.hpp"
#include "../vegetation/GrassStreamManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/RenderManager.hpp"
#include "../upscaling/UpscaleManager.hpp"
#include "material/MaterialInstanceTypes.hpp"
#include "material/MaterialManager.hpp"
#include "print/Log.hpp"
#include <algorithm>

namespace render::gpudriven
{
    GPUDrivenRenderer::GPUDrivenRenderer(core::Device& device, core::SwapChain& swapChain)
        : device(device), swapChain(swapChain)
    {
    }

    GPUDrivenRenderer::~GPUDrivenRenderer()
    {
        cleanup();
    }

    void GPUDrivenRenderer::init(vk::DescriptorSetLayout iblDescriptorSetLayout,
                                  const std::vector<vk::Format>& colorFormats, vk::Format depthFormat,
                                  vk::ImageView sceneDepthView)
    {
        if (initialized)
        {
            return;
        }

        cachedIBLLayout = iblDescriptorSetLayout;
        cachedColorFormats = colorFormats;
        cachedDepthFormat = depthFormat;

        mergedBuffer = std::make_unique<MergedMeshBuffer>(device);
        mergedBuffer->init();

        selectionMaskPipeline = std::make_unique<SelectionMaskPipeline>(device, swapChain);
        selectionMaskPipeline->init({.maxObjectCount = mergedBuffer->getMaxObjectCount()});
        selectionMaskPipeline->ensureMaskTarget(swapChain.getSwapchainExtent());

        if (meshStreamingEnabled)
        {
            meshStreamManager = std::make_unique<mesh::MeshStreamManager>(device, *mergedBuffer);
        }

        batchManager = std::make_unique<IndirectBatchManager>(device);
        if (!batchManager->initWithAutoConfig())
        {
            vfLogError("GPUDrivenRenderer: Failed to initialize batch manager - GPU memory allocation failed");
            if (!batchManager->init(2, 50000, 8))
            {
                vfLogError(
                    "GPUDrivenRenderer: Even minimal batch configuration failed - GPU-driven rendering unavailable");
                batchManager.reset();
            }
        }

        // VK-1813: one readback buffer per frame slot, sized for this batch manager's draw counts (fixed once it
        // is initialized). Without it the culling counters stay at zero; nothing else depends on it.
        if (batchManager)
        {
            cullingStatsReadback = std::make_unique<CullingStatsReadback>(device);
            if (!cullingStatsReadback->init(batchManager->getCombinedDrawCountBufferSize()))
                cullingStatsReadback.reset();
        }

        bindlessTextures = std::make_unique<BindlessTextureManager>(device);
        bindlessTextures->init();

        textureStreamManager = std::make_unique<TextureStreamManager>(device, *bindlessTextures);
        textureStreamManager->init();

        cullPipeline = std::make_unique<GPUCullLODPipeline>(device);
        cullPipeline->init();

        cameraBuffer = std::make_unique<GPUDrivenCameraBuffer>(device, swapChain);
        cameraBuffer->init();

        const auto& meshCaps = device.getMeshShaderCapabilities();
        meshShaderSupported = meshCaps.meshShaderSupported && meshCaps.taskShaderSupported;

        if (meshShaderSupported &&
            (MESHLET_MAX_VERTICES > meshCaps.maxMeshOutputVertices ||
                MESHLET_MAX_PRIMITIVES > meshCaps.maxMeshOutputPrimitives))
        {
            vfLogError(
                "GPUDrivenRenderer: Meshlet constants ({} vertices, {} primitives) exceed device limits ({}, {})",
                MESHLET_MAX_VERTICES, MESHLET_MAX_PRIMITIVES,
                meshCaps.maxMeshOutputVertices, meshCaps.maxMeshOutputPrimitives);
            meshShaderSupported = false;
        }

        if (meshShaderSupported)
        {
            meshletBuffer = std::make_unique<MeshletBuffer>(device);
            meshletBuffer->init();

            boneMatrixManager = std::make_unique<BoneMatrixManager>(device);
            boneMatrixManager->init();

            lightBufferManager = std::make_unique<lighting::GPULightBufferManager>(device);
            lightBufferManager->init();

            clusterGridManager = std::make_unique<lighting::ClusterGridManager>(device);
            clusterGridManager->init();

            lightCullingPipeline = std::make_unique<lighting::LightCullingPipeline>(device);
            lightCullingPipeline->init(
                clusterGridManager->getTotalClusters(),
                clusterGridManager->getDescriptorSetLayout(),
                lightBufferManager->getDescriptorSetLayout()
            );

            shadowSystem = std::make_unique<shadow::ShadowSystem>(device);
            shadowSystem->init();
            shadowSystem->setLightBufferManager(lightBufferManager.get());

            if (!shadowSystem || !shadowSystem->isInitialized())
            {
                vfLogError("GPUDrivenRenderer: Shadow system initialization failed");
                return;
            }

            lightBufferManager->setShadowSystem(shadowSystem.get());

            if (core::RenderManager::getGlobalDeletionQueue())
            {
                if (textureStreamManager)
                {
                    textureStreamManager->setDeletionQueue(core::RenderManager::getGlobalDeletionQueue());
                }
            }

            MeshPipelineInitInfo pipelineInfo{
                .iblLayout = iblDescriptorSetLayout,
                .bindlessTextureLayout = bindlessTextures->getDescriptorSetLayout(),
                .boneMatrixLayout = boneMatrixManager->getDescriptorSetLayout(),
                .lightDataLayout = lightBufferManager->getDescriptorSetLayout(),
                .clusterGridLayout = clusterGridManager->getDescriptorSetLayout(),
                .cullingOutputLayout = lightCullingPipeline->getDescriptorSetLayout(),
                .shadowDataLayout = shadowSystem->getShadowDataLayout(),
                .shadowTextureLayout = shadowSystem->getShadowTextureLayout(),
                .selectionCoverageLayout = selectionMaskPipeline->getDescriptorSetLayout(),
                // VK-1577: normally false at init; non-false only when a scene with baked probes is
                // reloaded and the flag was set before the renderer came up.
                .reflectionProbesEnabled = reflectionProbesEnabled,
                .colorAttachmentFormats = colorFormats,
                .depthAttachmentFormat = depthFormat
            };

            // VK-1493: create the toon profile table before the mesh pipelines so binding 6
            // can be wired immediately. Always present (even with no toon materials) so the
            // statically-used binding always points at a live buffer (slot 0 = default).
            toonProfileTable = std::make_unique<ToonProfileGpuTable>(device);
            toonProfileTable->init();
            ToonProfileGpuTable::setActive(toonProfileTable.get());

            meshShaderPipeline = std::make_unique<MeshShaderPipeline>(device, swapChain);
            if (vtCache.svtEnabled) meshShaderPipeline->setSVTSampleEnabled(true); // VK-1209
            meshShaderPipeline->init(pipelineInfo);

            pipelineInfo.transparentMode = true;
            transparentMeshShaderPipeline = std::make_unique<MeshShaderPipeline>(device, swapChain);
            if (vtCache.svtEnabled) transparentMeshShaderPipeline->setSVTSampleEnabled(true); // VK-1209
            transparentMeshShaderPipeline->init(pipelineInfo);

            // Bind the toon profile table (set-1 binding 6) on the opaque + transparent
            // pipelines now that their descriptor sets exist. WBOIT is wired in initWBOITPipeline.
            wireToonProfilePipelines();

            shadowSystem->initShadowPass(
                meshShaderPipeline->getPerDrawDataLayout(),
                meshShaderPipeline->getMeshletDataLayout(),
                meshShaderPipeline->getVertexDataLayout(),
                boneMatrixManager->getDescriptorSetLayout()
            );

            // VK-1479 B1: the page-binned shadow cull allocates its draw descriptor set from the
            // shared mesh per-draw layout (so the recorder can bind bin PerDrawData at set 0).
            shadowPageBinner = std::make_unique<ShadowPageBinner>(device);
            shadowPageBinner->init(meshShaderPipeline->getPerDrawDataLayout());

            if (meshStreamManager)
            {
                meshStreamManager->setMeshletBuffer(meshletBuffer.get());
            }

            if (vtCache.svtEnabled)
                ensureSVTManager(); // VK-1209: create the material SVT + register its atlas in bindless

            initTerrainSubsystems(iblDescriptorSetLayout, colorFormats, depthFormat);
            initWaterSubsystems(iblDescriptorSetLayout, colorFormats, depthFormat, sceneDepthView);
            initVegetationSubsystems(iblDescriptorSetLayout, colorFormats, depthFormat);
            initBillboardSubsystems(iblDescriptorSetLayout, colorFormats, depthFormat);

            // VK-1580: bind the global wind UBO (set-1 binding 7) on the opaque + transparent
            // pipelines now that the WindSystem exists. WBOIT is wired in initWBOITPipeline.
            wireWindPipelines();
        }
        else
        {
            vfLogError(
                "GPUDrivenRenderer: Mesh shaders not supported - GPU-driven rendering requires mesh shader support");
            vfLogError("GPUDrivenRenderer: The VK_EXT_mesh_shader extension with task shader support is required");
            return;
        }

        if (!materials.changeCallbackId)
        {
            materials.changeCallbackId = material::MaterialManager::instance().registerChangeCallback(
                [this](const std::string& materialPath) {
                    materials.pbrCache.erase(materialPath);
                    materials.registeredMaterials.erase(materialPath);
                    materials.failedMaterials.forget(materialPath);

                    if (!material::isInstanceFile(materialPath))
                    {
                        std::erase_if(materials.pbrCache, [](const auto& pair) {
                            return material::isInstanceFile(pair.first);
                        });
                        std::erase_if(materials.registeredMaterials, [](const auto& pair) {
                            return material::isInstanceFile(pair.first);
                        });
                        materials.failedMaterials.forgetIf(
                            [](const std::string& path) { return material::isInstanceFile(path); });
                    }

                    // VK-1486: a terrain layer may source this material for its PBR data. Flag the
                    // terrain layer buffer for re-resolve; the flatten early-out consumes it via
                    // exchange(). Over-invalidates (any material change), but the re-flatten is
                    // editor-time-only and gated, and this avoids racing on terrain-side state from
                    // the saver thread.
                    terrain.materialSourceDirty.store(true, std::memory_order_relaxed);
                });
        }

        initialized = true;
    }

    void GPUDrivenRenderer::initWBOITPipeline(const std::vector<vk::Format>& wboitColorFormats, vk::Format wboitDepthFormat)
    {
        if (!initialized || !meshShaderSupported || wboitColorFormats.empty()) return;

        cachedWBOITColorFormats = wboitColorFormats;
        cachedWBOITDepthFormat = wboitDepthFormat;

        vk::DescriptorSetLayout giLayout{};
        if (giCascadeManager)
        {
            auto* storage = giCascadeManager->getProbeStorage();
            if (storage && storage->isInitialized())
                giLayout = storage->getSamplingLayout();
        }

        vk::DescriptorSetLayout wboitCausticLayout{};
        if (water.causticsResources && water.causticsResources->isInitialized())
            wboitCausticLayout = water.causticsResources->getDescriptorSetLayout();

        wboitMeshShaderPipeline = std::make_unique<MeshShaderPipeline>(device, swapChain);
        // VK-1209 finding #3: compile SVT_ENABLED + set-1 bindings into WBOIT when SVT is already on,
        // mirroring the opaque/transparent pipelines — otherwise translucent meshes using an SVT-paged
        // texture get a bit-31-tagged index the non-SVT shader rejects and render untextured.
        if (vtCache.svtEnabled) wboitMeshShaderPipeline->setSVTSampleEnabled(true);
        wboitMeshShaderPipeline->init({
            .iblLayout = cachedIBLLayout,
            .bindlessTextureLayout = bindlessTextures->getDescriptorSetLayout(),
            .boneMatrixLayout = boneMatrixManager->getDescriptorSetLayout(),
            .lightDataLayout = lightBufferManager->getDescriptorSetLayout(),
            .clusterGridLayout = clusterGridManager->getDescriptorSetLayout(),
            .cullingOutputLayout = lightCullingPipeline->getDescriptorSetLayout(),
            .shadowDataLayout = shadowSystem->getShadowDataLayout(),
            .shadowTextureLayout = shadowSystem->getShadowTextureLayout(),
            .giProbeDataLayout = giLayout,
            .causticLayout = wboitCausticLayout,
            .worldMaskLayout = currentWorldMaskLayout(),
            .selectionCoverageLayout = selectionMaskPipeline->getDescriptorSetLayout(),
            .colorAttachmentFormats = wboitColorFormats,
            .depthAttachmentFormat = wboitDepthFormat,
            .wboitMode = true
        });

        if (giLayout && giCascadeManager)
        {
            auto* storage = giCascadeManager->getProbeStorage();
            wboitMeshShaderPipeline->updateGIProbeDescriptor(storage->getSamplingDescSet());
        }
        if (wboitCausticLayout)
            wboitMeshShaderPipeline->updateCausticDescriptor(water.causticsResources->getDescriptorSet());

        // VK-1209 finding #3: populate WBOIT's set-1 SVT bindings (3/4/5) if SVT is active — creates the
        // manager if this ran before the opaque path did, then wires all pipelines including WBOIT.
        if (vtCache.svtEnabled)
            ensureSVTManager();

        // VK-1493: bind the toon profile table on the freshly-created WBOIT pipeline
        // (re-wires opaque/transparent too, harmless — the buffer handle is stable).
        wireToonProfilePipelines();

        // VK-1580: bind the global wind UBO on the freshly-created WBOIT pipeline
        // (WindSystem exists by now; re-wiring opaque/transparent is harmless).
        wireWindPipelines();
    }

    void GPUDrivenRenderer::cleanup()
    {
        if (!initialized)
        {
            return;
        }

        if (materials.changeCallbackId)
        {
            material::MaterialManager::instance().unregisterChangeCallback(materials.changeCallbackId);
            materials.changeCallbackId = {};
        }

        materials.pbrCache.clear();
        materials.registeredMaterials.clear();
        materials.failedMaterials.clear();

        vk::Device vkDevice = device.getLogicalDevice();
        vkDevice.waitIdle();

        // VK-1493: destroy the toon profile table (device is idle here). Clear the static
        // accessor first so no late extraction can touch a half-torn-down table.
        ToonProfileGpuTable::setActive(nullptr);
        if (toonProfileTable) { toonProfileTable->cleanup(); toonProfileTable.reset(); }

        cleanupGI();
        // Safety net: ensure RT shadow resources are cleaned even if GI cleanup path missed them
        if (rtShadowProfiler) { rtShadowProfiler->cleanup(vkDevice); rtShadowProfiler.reset(); }
        if (rtShadowDenoiser) { rtShadowDenoiser->cleanup(); rtShadowDenoiser.reset(); }
        if (rtShadowPipeline) { rtShadowPipeline->cleanup(); rtShadowPipeline.reset(); }
        if (rtSpotShadowDenoiser) { rtSpotShadowDenoiser->cleanup(); rtSpotShadowDenoiser.reset(); }
        if (rtSpotShadowPipeline) { rtSpotShadowPipeline->cleanup(); rtSpotShadowPipeline.reset(); }
        if (accelStructManager) { accelStructManager->cleanup(); accelStructManager.reset(); }
        if (textureStreamManager) textureStreamManager->cleanup();
        if (volumetricPipeline) volumetricPipeline->cleanup();
        if (fogVolumeBufferManager) fogVolumeBufferManager->cleanup();
        for (auto& band : water.oceanBands) { if (band) band->cleanup(); }
        if (water.causticsResources) water.causticsResources->cleanup();
        if (water.pipeline) water.pipeline->cleanup();
        if (water.meshBuffer) water.meshBuffer->cleanup();
        if (billboard.meshShaderPipeline) billboard.meshShaderPipeline->cleanup();
        if (billboard.bufferManager) billboard.bufferManager->cleanup();
        if (billboard.streamManager) billboard.streamManager->cleanup();
        cleanupVegetation();
        if (terrain.pipeline) terrain.pipeline->cleanup();
        if (terrain.meshBuffer) terrain.meshBuffer->cleanup();
        if (depthPrepassPipeline) depthPrepassPipeline->cleanup();
        if (selectionMaskPipeline) selectionMaskPipeline->cleanup(); // VK-1490
        if (prepassHiZ) prepassHiZ->cleanup();
        if (depthPrepass) depthPrepass->cleanup();
        if (lightOcclusionCulling) lightOcclusionCulling->cleanup();
        if (wboitMeshShaderPipeline) wboitMeshShaderPipeline->cleanup();
        if (transparentMeshShaderPipeline) transparentMeshShaderPipeline->cleanup();
        if (meshShaderPipeline) meshShaderPipeline->cleanup();
        if (shadowSystem) shadowSystem->cleanup();
        if (shadowPageBinner) shadowPageBinner->cleanup();
        if (lightCullingPipeline) lightCullingPipeline->cleanup();
        if (clusterGridManager) clusterGridManager->cleanup();
        if (lightBufferManager) lightBufferManager->cleanup();
        if (boneMatrixManager) boneMatrixManager->cleanup();
        if (meshletBuffer) meshletBuffer->cleanup();
        if (cameraBuffer) cameraBuffer->cleanup();
        if (cullPipeline) cullPipeline->cleanup();
        if (bindlessTextures) bindlessTextures->cleanup();
        if (cullingStatsReadback) { cullingStatsReadback->cleanup(); cullingStatsReadback.reset(); } // VK-1813
        if (batchManager) batchManager->cleanup();
        if (mergedBuffer) mergedBuffer->cleanup();

        billboard.meshShaderPipeline.reset();
        billboard.bufferManager.reset();
        billboard.streamManager.reset();
        billboard.initialized = false;
        volumetricPipeline.reset();
        fogVolumeBufferManager.reset();
        meshStreamManager.reset();
        terrain.streamManager.reset();
        terrain.adapter.reset();
        terrain.pipeline.reset();
        terrain.meshBuffer.reset();
        // VK-1620: the scene mesh pipelines' RVT blend params (set 1, binding 9).
        if (rvtBlendParamsBuffer)
        {
            core::BufferUtilities::destroyBuffer(vkDevice, rvtBlendParamsBuffer,
                                                 rvtBlendParamsAllocation, device.getMemoryManager());
            rvtBlendParamsBuffer = nullptr;
            rvtBlendParamsMapped = nullptr;
        }
        for (auto& band : water.oceanBands) band.reset();
        // Cleanup composite descriptor resources
        if (water.multiBandOceanPool) { vkDevice.destroyDescriptorPool(water.multiBandOceanPool); water.multiBandOceanPool = nullptr; }
        if (water.multiBandOceanLayout) { vkDevice.destroyDescriptorSetLayout(water.multiBandOceanLayout); water.multiBandOceanLayout = nullptr; }
        water.multiBandOceanDescSet = nullptr;
        water.refractionResources.reset();
        // VK-1605/VK-1606: after the pipeline's dummy set stops referencing them, before the device
        // goes. The dummy set holds descriptors pointing at both textures.
        water.pipeline.reset();
        water.shoreDepthResources.reset();
        water.rippleSim.reset();
        water.meshBuffer.reset();
        depthPrepassPipeline.reset();
        selectionMaskPipeline.reset(); // VK-1490
        prepassHiZ.reset();
        depthPrepass.reset();
        lightOcclusionCulling.reset();
        wboitMeshShaderPipeline.reset();
        transparentMeshShaderPipeline.reset();
        meshShaderPipeline.reset();
        shadowSystem.reset();
        shadowPageBinner.reset();
        lightCullingPipeline.reset();
        clusterGridManager.reset();
        lightBufferManager.reset();
        boneMatrixManager.reset();
        meshletBuffer.reset();
        cameraBuffer.reset();
        cullPipeline.reset();
        renderTextureSlots.clear();
        bindlessTextures.reset();
        batchManager.reset();
        mergedBuffer.reset();

        initialized = false;
    }

    void GPUDrivenRenderer::setReflectionProbesEnabled(bool enabled)
    {
        if (reflectionProbesEnabled == enabled) return;
        reflectionProbesEnabled = enabled;

        // Before init the flag is simply remembered; the first pipeline build picks it up.
        if (!initialized) return;

        pipelinePermutationDirty = true;
        updateFormats(cachedColorFormats, cachedDepthFormat, cachedIBLLayout);
    }

    void GPUDrivenRenderer::updateFormats(const std::vector<vk::Format>& colorFormats, vk::Format depthFormat,
                                          vk::DescriptorSetLayout newIBLLayout)
    {
        if (!initialized) return;

        bool formatsChanged = (cachedColorFormats != colorFormats) || (cachedDepthFormat != depthFormat);
        bool iblLayoutChanged = (newIBLLayout && cachedIBLLayout != newIBLLayout);

        if (!formatsChanged && !iblLayoutChanged && !pipelinePermutationDirty) return;

        pipelinePermutationDirty = false;

        vfLogInfo("GPUDrivenRenderer: Updating formats/IBL layout, recreating pipelines");

        cachedColorFormats = colorFormats;
        cachedDepthFormat = depthFormat;
        if (newIBLLayout)
        {
            cachedIBLLayout = newIBLLayout;
        }

        bool canRecreate = true;
        if (!meshShaderPipeline)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: meshShaderPipeline is null");
            canRecreate = false;
        }
        if (!boneMatrixManager)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: boneMatrixManager is null");
            canRecreate = false;
        }
        if (!lightBufferManager)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: lightBufferManager is null");
            canRecreate = false;
        }
        if (!clusterGridManager)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: clusterGridManager is null");
            canRecreate = false;
        }
        if (!lightCullingPipeline)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: lightCullingPipeline is null");
            canRecreate = false;
        }
        if (!bindlessTextures)
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: bindlessTextures is null");
            canRecreate = false;
        }

        if (canRecreate && shadowSystem)
        {
            vk::DescriptorSetLayout giLayout{};
            if (giCascadeManager)
            {
                auto* storage = giCascadeManager->getProbeStorage();
                if (storage && storage->isInitialized())
                    giLayout = storage->getSamplingLayout();
            }

            vk::DescriptorSetLayout causticLayout{};
            if (water.causticsResources && water.causticsResources->isInitialized())
                causticLayout = water.causticsResources->getDescriptorSetLayout();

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
                .selectionCoverageLayout = selectionMaskPipeline->getDescriptorSetLayout(),
                .reflectionProbesEnabled = reflectionProbesEnabled, // VK-1577
                .colorAttachmentFormats = cachedColorFormats,
                .depthAttachmentFormat = cachedDepthFormat
            };

            meshShaderPipeline->recreate(pipelineInfo);
            if (giLayout && giCascadeManager)
            {
                auto* storage = giCascadeManager->getProbeStorage();
                meshShaderPipeline->updateGIProbeDescriptor(storage->getSamplingDescSet());
            }
            if (causticLayout)
                meshShaderPipeline->updateCausticDescriptor(water.causticsResources->getDescriptorSet());

            if (transparentMeshShaderPipeline)
            {
                pipelineInfo.transparentMode = true;
                transparentMeshShaderPipeline->recreate(pipelineInfo);
                pipelineInfo.transparentMode = false;
                if (giLayout && giCascadeManager)
                {
                    auto* storage = giCascadeManager->getProbeStorage();
                    transparentMeshShaderPipeline->updateGIProbeDescriptor(storage->getSamplingDescSet());
                }
                if (causticLayout)
                    transparentMeshShaderPipeline->updateCausticDescriptor(water.causticsResources->getDescriptorSet());
            }

            if (wboitMeshShaderPipeline && !cachedWBOITColorFormats.empty())
            {
                pipelineInfo.colorAttachmentFormats = cachedWBOITColorFormats;
                pipelineInfo.depthAttachmentFormat = cachedWBOITDepthFormat;
                pipelineInfo.wboitMode = true;
                wboitMeshShaderPipeline->recreate(pipelineInfo);
                if (giLayout && giCascadeManager)
                {
                    auto* storage = giCascadeManager->getProbeStorage();
                    wboitMeshShaderPipeline->updateGIProbeDescriptor(storage->getSamplingDescSet());
                }
                if (causticLayout)
                    wboitMeshShaderPipeline->updateCausticDescriptor(water.causticsResources->getDescriptorSet());
            }

            if (terrain.pipeline)
            {
                // VK-1577: terrain must track the mesh permutation, or a probe-lit floor and the
                // objects standing on it disagree exactly where they meet.
                terrain.pipeline->setReflectionProbesEnabled(reflectionProbesEnabled);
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

            if (water.pipeline)
            {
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
                    cachedColorFormats, cachedDepthFormat
                });
            }

            if (vegetation.grassMeshPipeline && vegetation.grassMeshPipeline->isInitialized())
            {
                vegetation.grassMeshPipeline->recreate(
                    cameraBuffer->getDescriptorSetLayout(),
                    vegetation.windSystem ? vegetation.windSystem->getDescriptorSetLayout() : vk::DescriptorSetLayout{},
                    lightBufferManager ? lightBufferManager->getDescriptorSetLayout() : vk::DescriptorSetLayout{},
                    bindlessTextures ? bindlessTextures->getDescriptorSetLayout() : vk::DescriptorSetLayout{},
                    cachedColorFormats, cachedDepthFormat);
            }
        }
        else
        {
            vfLogError("GPUDrivenRenderer::recreatePipelines: Cannot recreate pipeline due to missing components");
        }
    }

}
