#include "GPUDrivenRenderer.hpp"
#include "scene/ToonProfileGpuTable.hpp" // VK-1493: complete type for getBuffer()/uploadIfDirty()
#include "../vegetation/WindSystem.hpp" // VK-1580: complete type for windSystem->getBuffer()
#include "SelectionMaskPipeline.hpp" // VK-1490
#include "../virtualtexture/svt/SVTManager.hpp"
#include "terrain/TerrainRVTLayout.hpp"  // VK-1620: terrainRVTWorldHeightPlaneIndex
#include "terrain/TerrainRVTManager.hpp" // VK-1620: getPool()/getImageInfo() for the blend params
#include "../../core/BufferUtilities.hpp" // VK-1620: the blend params buffer
#include "../../core/Device.hpp"          // VK-1620: getLogicalDevice/getPhysicalDevice/getMemoryManager
#include <cstring>
#include "../occlusion/HiZBuffer.hpp"
#include "../occlusion/DepthPrepass.hpp"
#include "../mesh/MeshTypes.hpp"
#include "../mesh/MeshStreamManager.hpp"
#include "../material/MaterialTextureCache.hpp"
#include "../material/MaterialPBRExtractor.hpp"
#include "../../animation/RuntimeAnimatorSystem.hpp"
#include "../../animation/AnimatorStateMachine.hpp"
#include "../../animation/AnimationLayerStack.hpp"
#include "../../core/Texture.hpp"
#include "resource/ResourceManager.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/Types.hpp"
#include "asset/AssetRef.hpp"
#include "material/MaterialInstanceTypes.hpp"
#include "../../core/SwapChain.hpp"
#include "components/Components.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "scene/EntityRegistry.hpp"
#include "print/Log.hpp"
#include "memory/GpuAllocationStats.hpp"   // VK-1539: diagnosticsActive gate
#include "memory/VramAssetSnapshot.hpp"    // VK-1539: per-asset VRAM attribution publish
#include <algorithm>
#include <unordered_map>

namespace render::gpudriven
{
    // VK-1334: per-thread RTT state, so concurrent recording of the main pass (Render task)
    // and an RTT pre-pass (RenderTexture task) cannot stomp on each other's overrides. Each
    // task runs to completion on one worker thread, so begin/record/end happen on the same TLS.
    namespace
    {
        thread_local vk::DescriptorSet tlsActiveCullDescriptorSet = nullptr;
        thread_local bool tlsHasTerrainViewProjectionOverride = false;
        thread_local glm::mat4 tlsTerrainViewProjectionOverride{1.0f};
        thread_local uint32_t tlsRTTCullingMask = 0xFFFFFFFFu;
        // VK-1604: unambiguous "am I recording an RTT / reflection-probe view" flag. The culling
        // mask cannot answer that - its default 0xFFFFFFFF is indistinguishable from an RTT camera
        // that sees every layer. Water needs a definite answer because RTT views render into their
        // own depth image while set 9 still points at the MAIN view's color copy and depth.
        thread_local bool tlsInRTTContext = false;
    }

    void GPUDrivenRenderer::updateScene(
        const std::vector<mesh::MeshRenderData>& opaqueObjects,
        const glm::mat4& view,
        const glm::mat4& projection,
        const glm::vec3& cameraPosition,
        float nearPlane,
        float farPlane,
        float time)
    {
        if (!initialized || !enabled)
        {
            return;
        }

        // Advance staging frame indices for double-buffered CPU→GPU uploads
        if (mergedBuffer)
            mergedBuffer->advanceStagingFrame();
        if (boneMatrixManager)
            boneMatrixManager->advanceStagingFrame();

        updateMeshStreaming(opaqueObjects, cameraPosition);
        registerSceneMaterialTextures(opaqueObjects);

        // Update texture mip streaming distances and state
        if (textureStreamManager)
        {
            static uint64_t textureStreamFrame = 0;

            // Compute min distance from camera to each streamed texture
            textureStreamManager->resetDistances();
            for (const auto& meshRender : opaqueObjects)
            {
                glm::vec3 objPos = glm::vec3(meshRender.modelMatrix[3]);
                float dist = glm::length(objPos - cameraPosition);

                auto updateTexDist = [&](const std::string& matPath)
                {
                    if (matPath.empty()) return;
                    auto it = materials.pbrCache.find(matPath);
                    if (it == materials.pbrCache.end()) return;
                    const auto& pbr = it->second;
                    const std::string* paths[] = {
                        &pbr.albedoTexturePath, &pbr.normalTexturePath, &pbr.ormTexturePath,
                        &pbr.metallicTexturePath, &pbr.roughnessTexturePath, &pbr.aoTexturePath,
                        &pbr.emissionTexturePath, &pbr.heightTexturePath
                    };
                    for (const auto* p : paths)
                    {
                        if (!p->empty())
                            textureStreamManager->updateTextureDistance(*p, dist);
                    }
                };

                updateTexDist(meshRender.defaultMaterialPath);
                for (const auto& [name, subMat] : meshRender.submeshMaterials)
                {
                    updateTexDist(subMat.materialPath);
                }
            }

            textureStreamManager->update(cameraPosition, textureStreamFrame++);
        }

        // VK-1539: publish per-asset VRAM attribution for the Memory Diagnostics window. Runs on
        // the render thread (walking the managers' live containers is only safe here) and is a
        // no-op unless the profiler window is open (diagnosticsActive) and its throttle is due.
        publishVramAttribution();

        TextureIndexResolver textureResolver = createTextureResolver();
        ShaderGroupResolver shaderGroupResolver = [this](const std::string& materialPath) -> uint32_t {
            if (materialPath.empty()) return 0;
            auto it = materials.pbrCache.find(materialPath);
            if (it != materials.pbrCache.end())
            {
                if (it->second.blendMode == material::BlendMode::Translucent)
                    return SHADER_GROUP_TRANSPARENT;
                if (it->second.blendMode == material::BlendMode::Additive ||
                    it->second.blendMode == material::BlendMode::Multiply)
                    return SHADER_GROUP_BLEND;
            }
            return 0;
        };
        BoneOffsetResolver boneOffsetResolver = updateAnimationBones();

        // VK-1493: resolve toon shading from the material path (defaultMaterialPath
        // fallback for the streaming path), reading the same pbrCache as above.
        ShadingResolver shadingResolver = [this](const std::string& materialPath)
            -> std::pair<uint8_t, uint8_t> {
            if (materialPath.empty()) return {0, 0};
            auto it = materials.pbrCache.find(materialPath);
            if (it != materials.pbrCache.end())
                return {it->second.shadingModel, it->second.toonProfileIndex};
            return {0, 0};
        };

        // VK-1620/VK-1648: same defaultMaterialPath fallback as shadingResolver, so a blend
        // authored on the mesh's own material applies on the object-streaming path too — not just
        // in the editor viewport, which reads pbrCache directly.
        TerrainBlendResolver terrainBlendResolver = [this](const std::string& materialPath)
            -> TerrainBlendParams {
            if (materialPath.empty()) return {};
            auto it = materials.pbrCache.find(materialPath);
            if (it == materials.pbrCache.end()) return {};
            return {it->second.blendToTerrain, it->second.terrainBlendBand,
                    it->second.terrainBlendContrast};
        };

        ObjectResolvers resolvers{textureResolver, shaderGroupResolver, boneOffsetResolver,
                                  shadingResolver, terrainBlendResolver, time, cameraPosition};

        // Streaming never starts: this count is only written by update(), which runs only once streaming has started.
        // Opening the gate needs other work first, see VK-1899.
        bool useStreaming = objectStreamingEnabled && objectStreamManager
                           && objectStreamManager->getStats().totalRegistered > 0;

        if (useStreaming)
        {
            if (!mergedBuffer->isPersistentMode())
            {
                mergedBuffer->setPersistentMode(true);
            }
            auto& registry = scene::EntityRegistry::getRegistry();
            objectStreamManager->update(cameraPosition, resolvers, registry);
        }
        else
        {
            if (mergedBuffer->isPersistentMode())
            {
                mergedBuffer->setPersistentMode(false);
            }
            mergedBuffer->updateObjects(opaqueObjects, resolvers);
        }

        // VK-1490: the selection bitmask must snapshot the SAME slot rebuild the
        // GPU consumes this frame — slots reshuffle every frame with the
        // camera-culled draw list, so writing the bits any later (e.g. at
        // SelectionMask record time) can pair stale bits with new slots and
        // highlight the wrong submeshes while the camera moves. The streaming
        // (persistent-slot) path never resolves selection slots, so it writes an
        // empty mask.
        if (selectionMaskPipeline && selectionMaskPipeline->isInitialized())
        {
            if (useStreaming)
            {
                selectionMaskPipeline->writeSelectionBits({});
            }
            else
            {
                selectionMaskPipeline->writeSelectionBits(mergedBuffer->getSelectedObjectSlots());
            }
        }

        uint32_t objectCount = useStreaming
            ? mergedBuffer->getActiveObjectCount()
            : mergedBuffer->getObjectCount();

        // VK-1415: the main viewport always renders ALL layers. The per-camera render-layer
        // cullingMask is applied only to RTT/secondary camera cull passes (beginRTTContext),
        // because this single object-cull also feeds the shared shadow (VSM) pass — masking the
        // main view here would drop shadow casters and affect other views. So the main camera's
        // CameraComponent.cullingMask is intentionally ignored; cameraParams.cullingMask keeps its
        // 0xFFFFFFFF default below.
        CameraUpdateParams cameraParams{
            .view = view,
            .projection = projection,
            .cameraPosition = cameraPosition,
            .nearPlane = nearPlane,
            .farPlane = farPlane,
            .time = time,
            .objectCount = objectCount,
            .hiZMipLevels = hiZMipLevels,
            .frustumCullingEnabled = culling.frustumCullingEnabled,
            .occlusionCullingEnabled = culling.occlusionCullingEnabled,
            .lodSelectionEnabled = culling.lodSelectionEnabled,
            .lodCrossfadeEnabled = culling.lodCrossfadeEnabled,
            .distanceCullingEnabled = culling.distanceCullingEnabled,
            .categoryDistances = {culling.categoryDistances[0], culling.categoryDistances[1], culling.categoryDistances[2], culling.categoryDistances[3], culling.categoryDistances[4], culling.categoryDistances[5], culling.categoryDistances[6]},
            .shadowDistanceMultiplier = culling.shadowDistanceMultiplier,
            .globalLodBias = culling.globalLodBias,
            .batchManager = batchManager.get()
            // .cullingMask intentionally omitted -> 0xFFFFFFFF default (main view = all layers).
        };
        cameraBuffer->update(cameraParams);

        cachedCamera.view = view;
        cachedCamera.projection = projection;
        cachedCamera.position = cameraPosition;
        cachedCamera.nearPlane = nearPlane;
        cachedCamera.farPlane = farPlane;
        cachedCamera.time = time;

        if (terrain.pipeline)
        {
            terrain.pipeline->setViewProjection(projection * view);
        }

        updateClusterGrid(projection, nearPlane, farPlane);
        updatePipelineDescriptors();

        // Phase 3: Detect scene changes for shadow page invalidation
        uint32_t currentObjectCount = objectCount;
        if (shadowSystem && shadowSystem->isInitialized())
        {
            if (currentObjectCount != stats.totalObjects)
            {
                shadowSystem->notifySceneChanged();
            }
        }

        stats.totalObjects = currentObjectCount;
        // VK-1579: instance-transform total (foliage/vegetation/mesh) — bounded by MAX_GPU_INSTANCES.
        stats.totalInstances = mergedBuffer ? mergedBuffer->getInstanceCount() : 0;

        // Compute per-(batch, shaderGroup) occupancy so empty sections can skip their
        // indirect draw. Identity-mapped in edit mode; in play mode slot indices over-mark
        // inactive slots (safe superset, never under-marks). The RTT/minimap view renders the
        // same object set via the same batchManager, so this single pass covers it too.
        if (batchManager && mergedBuffer)
        {
            const uint32_t occCount = mergedBuffer->isPersistentMode()
                ? static_cast<uint32_t>(mergedBuffer->getCPUObjectData().size())
                : mergedBuffer->getObjectCount();
            batchManager->recomputeOccupancy(mergedBuffer->getCPUObjectData(), occCount);
        }
    }

    void GPUDrivenRenderer::beginRTTContext(const RTTRenderContext& ctx, const RTTCameraParams& params)
    {
        if (!initialized || !enabled || !ctx.cameraBuffer)
        {
            return;
        }

        // Fill the per-RTT GPU-cull camera buffer with the RTT camera params. This writes only
        // to the caller-owned buffer; the shared main cameraBuffer is untouched.
        CameraUpdateParams cameraParams{
            .view = params.view,
            .projection = params.projection,
            .cameraPosition = params.cameraPosition,
            .nearPlane = params.nearPlane,
            .farPlane = params.farPlane,
            .time = 0.0f,
            .objectCount = mergedBuffer ? mergedBuffer->getObjectCount() : 0,
            .hiZMipLevels = hiZMipLevels,
            .frustumCullingEnabled = culling.frustumCullingEnabled,
            .occlusionCullingEnabled = false,  // No HiZ data for RTT
            .lodSelectionEnabled = culling.lodSelectionEnabled,
            .lodCrossfadeEnabled = culling.lodCrossfadeEnabled,
            .distanceCullingEnabled = culling.distanceCullingEnabled,
            .categoryDistances = {culling.categoryDistances[0], culling.categoryDistances[1], culling.categoryDistances[2], culling.categoryDistances[3], culling.categoryDistances[4], culling.categoryDistances[5], culling.categoryDistances[6]},
            .shadowDistanceMultiplier = culling.shadowDistanceMultiplier,
            .globalLodBias = culling.globalLodBias,
            .batchManager = batchManager.get(),
            .screenWidth = params.screenWidth,
            .screenHeight = params.screenHeight,
            .cullingMask = params.cullingMask
        };
        ctx.cameraBuffer->update(cameraParams);

        // Make subsequent cull dispatches on THIS THREAD use the per-RTT descriptor set
        // (binding 1 -> RTT camera buffer). Thread-local so a concurrently-recording main pass
        // on another worker thread is not affected. Cleared by endRTTContext().
        tlsActiveCullDescriptorSet = ctx.cullDescriptorSet;

        // Per-thread terrain view-projection override. The terrain pipeline's
        // `viewProjection` member is shared; mutating it would race with a concurrent main
        // recording. Instead we publish the RTT VP through TLS and read it back at terrain
        // push-constant build time on this thread only.
        tlsHasTerrainViewProjectionOverride = true;
        tlsTerrainViewProjectionOverride = params.projection * params.view;
        tlsRTTCullingMask = params.cullingMask;
        tlsInRTTContext = true;
    }

    void GPUDrivenRenderer::endRTTContext()
    {
        if (!initialized || !enabled)
        {
            return;
        }

        tlsActiveCullDescriptorSet = nullptr;
        tlsHasTerrainViewProjectionOverride = false;
        tlsRTTCullingMask = 0xFFFFFFFFu;
        tlsInRTTContext = false;
    }

    vk::DescriptorSet GPUDrivenRenderer::getThreadLocalCullDescriptorSet()
    {
        return tlsActiveCullDescriptorSet;
    }

    bool GPUDrivenRenderer::tryGetThreadLocalTerrainViewProjection(glm::mat4& outVP)
    {
        if (!tlsHasTerrainViewProjectionOverride)
        {
            return false;
        }
        outVP = tlsTerrainViewProjectionOverride;
        return true;
    }

    uint32_t GPUDrivenRenderer::getThreadLocalRTTCullingMask()
    {
        return tlsRTTCullingMask;
    }

    bool GPUDrivenRenderer::isThreadLocalRTTContext()
    {
        return tlsInRTTContext;
    }

    vk::DescriptorSet GPUDrivenRenderer::allocateRTTCullDescriptorSet(vk::DescriptorPool externalPool,
                                                                       vk::Buffer externalCameraBuffer)
    {
        if (!cullPipeline)
        {
            return nullptr;
        }
        return cullPipeline->allocateExternalDescriptorSet(externalPool, externalCameraBuffer);
    }

    void GPUDrivenRenderer::releaseRTTCullDescriptorSet(vk::DescriptorSet rttSet)
    {
        if (cullPipeline)
        {
            cullPipeline->releaseExternalDescriptorSet(rttSet);
        }
    }

    vk::DescriptorSetLayout GPUDrivenRenderer::getCullDescriptorSetLayout() const
    {
        if (!cullPipeline)
        {
            return nullptr;
        }
        return cullPipeline->getDescriptorSetLayout();
    }

    void GPUDrivenRenderer::publishVramAttribution()
    {
        // Gate 1: skip entirely unless the Memory Diagnostics window is open (it sets
        // diagnosticsActive every frame). Gate 2: throttle the O(assets) walk to once every
        // kVramAttributionInterval frames, matching the GpuMemorySnapshot cadence.
        if (!memory::GpuAllocationStats::diagnosticsActive.load(std::memory_order_relaxed))
            return;
        if ((vramAttributionFrame++ % kVramAttributionInterval) != 0)
            return;

        memory::VramAssetSnapshot snap;
        if (textureStreamManager)
            textureStreamManager->appendVramRows(snap.rows, snap.textureTotalBytes);
        if (mergedBuffer)
            mergedBuffer->appendVramRows(snap.rows, snap.meshTotalBytes);
        if (svtManager)
            svtManager->appendVramRows(snap.rows, snap.vtTotalBytes);

        // Keep the top-N largest consumers, sorted bytes-descending for the editor table.
        constexpr size_t kMaxRows = 128;
        const auto byBytesDesc = [](const memory::VramAssetRow& a, const memory::VramAssetRow& b)
        { return a.bytes > b.bytes; };
        if (snap.rows.size() > kMaxRows)
        {
            std::partial_sort(snap.rows.begin(), snap.rows.begin() + kMaxRows, snap.rows.end(), byBytesDesc);
            snap.rows.resize(kMaxRows);
        }
        else
        {
            std::sort(snap.rows.begin(), snap.rows.end(), byBytesDesc);
        }

        snap.generation = ++vramAttributionGeneration;
        memory::VramAssetSnapshot::publish(std::move(snap));
    }

    void GPUDrivenRenderer::updateMeshStreaming(const std::vector<mesh::MeshRenderData>& opaqueObjects,
                                                 const glm::vec3& cameraPosition)
    {
        if (!meshStreamManager)
        {
            return;
        }

        for (const auto& meshRender : opaqueObjects)
        {
            meshStreamManager->requestMesh(meshRender.meshPath);
        }

        meshStreamManager->update(cameraPosition);
    }

    void GPUDrivenRenderer::releaseMeshAsset(const std::string& meshPath)
    {
        if (meshStreamManager)
        {
            meshStreamManager->unrequestMesh(meshPath);

            // VK-1867: World-mode object slots point into the freed geometry (an in-memory mesh keeps its own).
            if (objectStreamManager && !meshStreamManager->isInMemoryMesh(meshPath))
                objectStreamManager->requeueObjectsUsingMesh(meshPath, scene::EntityRegistry::getRegistry());
        }
    }

    void GPUDrivenRenderer::releaseTextureAsset(const std::string& texturePath)
    {
        // Streamed textures own their bindless slot and GPU image — release them
        // through the stream manager so re-registering after release works
        // (a stale stream entry would return a freed bindless index).
        bool wasStreamed = textureStreamManager && textureStreamManager->unregisterTexture(texturePath);
        if (!wasStreamed && bindlessTextures)
        {
            bindlessTextures->unregisterTexture(texturePath);
        }
        if (materials.textureCache)
        {
            materials.textureCache->unloadTexture(texturePath);
        }
        // VK-1209 finding #9: release the SVT registration too, or its page-table block + resident tiles
        // leak until the shared table exhausts, and the resolver keeps handing the shader a dead tag.
        if (svtManager)
        {
            svtManager->unregisterTexture(texturePath);
            svtTaggedIndices.erase(texturePath);
        }

        // Invalidate any materials that used this texture so they re-register on next use
        std::vector<std::string> materialsToInvalidate;
        for (const auto& [matPath, pbrValues] : materials.pbrCache)
        {
            if (pbrValues.albedoTexturePath == texturePath ||
                pbrValues.normalTexturePath == texturePath ||
                pbrValues.ormTexturePath == texturePath ||
                pbrValues.metallicTexturePath == texturePath ||
                pbrValues.roughnessTexturePath == texturePath ||
                pbrValues.aoTexturePath == texturePath ||
                pbrValues.emissionTexturePath == texturePath ||
                pbrValues.heightTexturePath == texturePath)
            {
                materialsToInvalidate.push_back(matPath);
            }
        }
        for (const auto& matPath : materialsToInvalidate)
        {
            materials.registeredPaths.erase(matPath);
            materials.pbrCache.erase(matPath);
        }
    }

    void GPUDrivenRenderer::releaseMaterialAsset(const std::string& materialPath)
    {
        if (materials.textureCache)
        {
            materials.textureCache->invalidateMaterialDescriptorSet(materialPath);
        }
        materials.registeredPaths.erase(materialPath);
        materials.pbrCache.erase(materialPath);
        materials.loaded.erase(materialPath);
    }

    void GPUDrivenRenderer::registerSceneMaterialTextures(const std::vector<mesh::MeshRenderData>& opaqueObjects)
    {
        if (!materials.textureCache || !bindlessTextures)
        {
            return;
        }

        for (const auto& meshRender : opaqueObjects)
        {
            if (!meshRender.defaultMaterialPath.empty())
            {
                registerMaterialTextures(meshRender.defaultMaterialPath);
            }

            for (const auto& [submeshName, subMat] : meshRender.submeshMaterials)
            {
                if (!subMat.materialPath.empty())
                {
                    registerMaterialTextures(subMat.materialPath);
                }
            }
        }
    }

    TextureIndexResolver GPUDrivenRenderer::createTextureResolver()
    {
        if (!bindlessTextures)
        {
            return nullptr;
        }

        return [this](const std::string& materialPath, TextureSlotType slot) -> uint32_t
        {
            if (materialPath.empty())
            {
                return INVALID_TEXTURE_INDEX;
            }

            auto it = materials.pbrCache.find(materialPath);
            if (it == materials.pbrCache.end())
            {
                it = materials.pbrCache.emplace(materialPath,
                                      mesh::MaterialPBRExtractor::extractPBRFromPath(materialPath)).first;
            }

            const auto& pbrValues = it->second;

            std::string texPath;
            switch (slot)
            {
            case TextureSlotType::Albedo: texPath = pbrValues.albedoTexturePath;
                break;
            case TextureSlotType::Normal: texPath = pbrValues.normalTexturePath;
                break;
            case TextureSlotType::ORM: texPath = pbrValues.ormTexturePath;
                break;
            case TextureSlotType::Metallic: texPath = pbrValues.metallicTexturePath;
                break;
            case TextureSlotType::Roughness: texPath = pbrValues.roughnessTexturePath;
                break;
            case TextureSlotType::AO: texPath = pbrValues.aoTexturePath;
                break;
            case TextureSlotType::Emission: texPath = pbrValues.emissionTexturePath;
                break;
            case TextureSlotType::Height: texPath = pbrValues.heightTexturePath;
                break;
            default: return INVALID_TEXTURE_INDEX;
            }

            if (texPath.empty())
            {
                return INVALID_TEXTURE_INDEX;
            }

            // VK-1209: SVT-backed textures resolve to their bit-31-tagged index so the mesh shader
            // pages them through the SVT page table instead of sampling the bindless slot directly.
            if (svtManager)
            {
                auto sit = svtTaggedIndices.find(texPath);
                if (sit != svtTaggedIndices.end())
                    return sit->second;
            }

            return bindlessTextures->getTextureIndex(texPath);
        };
    }

    void GPUDrivenRenderer::ensureSVTManager()
    {
        if (!vtCache.svtEnabled || !bindlessTextures)
            return;

        if (!svtManager)
        {
            svtManager = std::make_unique<SVTManager>(device);
            SVTManager::Config cfg;
            cfg.poolBudgetMB = vtCache.svtPoolBudgetMB;
            cfg.pagesPerFrame = vtCache.pagesPerFrame;
            cfg.evictionAgeFrames = vtCache.evictionAgeFrames;
            cfg.pageLinearMaps = vtCache.svtPageLinearMaps; // VK-1480: create the Unorm pool too
            svtManager->init(cfg);

            // UE5-style: each pool's BC7 atlas lives in the bindless heap; its slot is baked into
            // every owning image's info (pad0). Pool 0 = sRGB (albedo/emission), 1 = Unorm (data maps).
            for (uint32_t p = 0; p < svtManager->poolCount(); ++p)
            {
                const vt::VTPhysicalPool* pool = svtManager->getPool(p);
                if (!pool)
                    continue;
                const char* atlasKey = (p == 0) ? "__svt_atlas_srgb__" : "__svt_atlas_unorm__";
                const uint32_t atlasIdx = bindlessTextures->registerTexture(
                    atlasKey, pool->planeView(0), pool->getSampler());
                // VK-1482 finding #1: registerTexture dedups by path and returns the pre-existing slot
                // WITHOUT re-writing the descriptor. On an SVT disable->re-enable the old atlas view was
                // destroyed, so force the slot onto the freshly-created pool's view/sampler (safe here —
                // the SVT toggle runs at the pipeline-recreate/idle point).
                bindlessTextures->updateTexture(atlasIdx, pool->planeView(0), pool->getSampler());
                svtManager->setAtlasBindlessIndex(p, atlasIdx);
            }
        }

        wireSVTPipelines();
    }

    void GPUDrivenRenderer::wireSVTPipelines()
    {
        if (!svtManager)
            return;
        // Point the mesh pipelines' set-1 SVT bindings at the manager's current buffers.
        auto wire = [&](MeshShaderPipeline* p)
        {
            if (p && p->isSVTSampleEnabled())
                p->updateSVTResources(svtManager->getPageTableBuffer(), svtManager->getFeedbackBuffer(),
                                      svtManager->getImageInfoBuffer());
        };
        wire(meshShaderPipeline.get());
        wire(transparentMeshShaderPipeline.get());
        wire(wboitMeshShaderPipeline.get());
    }

    // --- VK-1620 mesh-into-terrain blending ---------------------------------------------------
    //
    // The scene mesh pipeline is at the 16-bound-set ceiling (see MeshShaderPipeline.cpp's set-13
    // collapse note), and its set 5 is bone matrices, so the terrain's own set-5 RVT block cannot
    // simply be bound here. This follows VK-1209's SVT precedent instead: the atlas planes go in
    // the bindless heap and only the page table + params ride set 1.
    void GPUDrivenRenderer::createRVTBlendParamsBuffer()
    {
        if (rvtBlendParamsBuffer)
            return;

        core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice());
        request.size = 64; // mirrors RVTBlendParams in mesh_shader_gpudriven.glsl
        request.usage = vk::BufferUsageFlagBits::eStorageBuffer;
        request.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                             vk::MemoryPropertyFlagBits::eHostCoherent;
        core::BufferUtilities::createBuffer(request, rvtBlendParamsBuffer, rvtBlendParamsAllocation,
                                            device.getMemoryManager());
        rvtBlendParamsMapped = rvtBlendParamsAllocation.mappedPtr;
        if (rvtBlendParamsMapped)
            std::memset(rvtBlendParamsMapped, 0, request.size);
    }

    void GPUDrivenRenderer::wireRVTBlendPipelines()
    {
        if (!terrainRVT || !bindlessTextures || !terrain.rvtWorldHeight)
            return;
        const vt::VTPhysicalPool* pool = terrainRVT->getPool();
        if (!pool)
            return;

        createRVTBlendParamsBuffer();
        if (!rvtBlendParamsMapped)
            return;

        // Which pool plane holds the world height depends on whether the detail planes are there.
        const uint32_t heightPlane = terrainRVTWorldHeightPlaneIndex(terrain.detailMaps);
        if (pool->planeCount() <= heightPlane)
            return; // the pool was built without the plane — nothing to blend against

        // Register with the POOL's sampler, not the heap's default: BindlessTextureManager keeps a
        // sampler per slot, so this reproduces the terrain's own set-5 filtering exactly (linear,
        // mipmapMode eNearest, ClampToEdge, no anisotropy). vtLookup returns raw atlas UVs inside a
        // page's bordered interior, so any other addressing mode would bleed across tiles.
        struct PlaneReg { const char* key; uint32_t plane; };
        const PlaneReg planes[3] = {
            {"__rvt_atlas_albedo__", 0},
            {"__rvt_atlas_orm__", 1},
            {"__rvt_atlas_height__", heightPlane},
        };
        uint32_t slots[3]{};
        for (uint32_t i = 0; i < 3; ++i)
        {
            slots[i] = bindlessTextures->registerTexture(planes[i].key,
                                                          pool->planeView(planes[i].plane),
                                                          pool->getSampler());
            // registerTexture dedups by key and returns the existing slot WITHOUT rewriting the
            // descriptor, so on an RVT rebuild the slot would still point at the destroyed view.
            // Same hazard VK-1482 finding #1 documents for the SVT atlas, same fix.
            bindlessTextures->updateTexture(slots[i], pool->planeView(planes[i].plane),
                                            pool->getSampler());
        }

        struct alignas(16) RVTBlendParamsCPU
        {
            vt::GPUVTImageInfo img;
            float worldMinX, worldMinZ;
            float invExtentX, invExtentZ;
            float virtualResTexels;
            float heightMin, heightRange;
            float pad;
        } params{};
        static_assert(sizeof(RVTBlendParamsCPU) == 64, "must match RVTBlendParams in the mesh shader");

        params.img = terrainRVT->getImageInfo();
        // The atlas bindless slots ride the image-info padding, exactly as SVT carries its atlas
        // slot in pad0 — no struct growth, and they travel with the image they describe.
        params.img.pad0 = slots[0];
        params.img.pad1 = slots[1];
        params.img.pad2 = slots[2];
        params.worldMinX = rvtWorldMin.x;
        params.worldMinZ = rvtWorldMin.y;
        const glm::vec2 extent = glm::max(rvtWorldMax - rvtWorldMin, glm::vec2(1.0f));
        params.invExtentX = 1.0f / extent.x;
        params.invExtentZ = 1.0f / extent.y;
        params.virtualResTexels = terrainRVT->virtualResTexelsX();
        params.heightMin = rvtHeightMin;
        params.heightRange = rvtHeightRange;
        std::memcpy(rvtBlendParamsMapped, &params, sizeof(params));

        auto wire = [&](MeshShaderPipeline* p)
        {
            if (p && p->isRVTBlendEnabled())
                p->updateRVTBlendResources(terrainRVT->getPageTableBuffer(), rvtBlendParamsBuffer);
        };
        wire(meshShaderPipeline.get());
        wire(transparentMeshShaderPipeline.get());
        wire(wboitMeshShaderPipeline.get());
    }

    void GPUDrivenRenderer::applyRVTBlendToggle()
    {
        if (!initialized || !meshShaderPipeline)
            return;

        // The blend needs a live RVT manager AND a pool that actually carries the height plane.
        // Anything less and the macro must be off, because bindings 8/9 become statically used the
        // moment it is on and would point at buffers a terrainRVT.reset() has already destroyed.
        const bool enable = vtCache.rvtEnabled && terrain.rvtWorldHeight && terrainRVT != nullptr;
        if (meshShaderPipeline->isRVTBlendEnabled() == enable)
        {
            // Already in the right mode; still re-point the descriptors, because the manager may
            // have been rebuilt underneath us (detail-maps permutation change) and the old page
            // table / atlas views are gone.
            if (enable)
                wireRVTBlendPipelines();
            return;
        }

        meshShaderPipeline->setRVTBlendEnabled(enable);
        if (transparentMeshShaderPipeline) transparentMeshShaderPipeline->setRVTBlendEnabled(enable);
        if (wboitMeshShaderPipeline) wboitMeshShaderPipeline->setRVTBlendEnabled(enable);

        // Reuses the SVT recreate: it rebuilds all three scene mesh pipelines from their current
        // flags, which now include this one.
        recreateScenePipelinesForSVT();

        if (enable)
            wireRVTBlendPipelines();

        vfLogInfo("VK-1620 mesh-into-terrain blending: {}", enable ? "ON" : "OFF");
    }

    void GPUDrivenRenderer::wireToonProfilePipelines()
    {
        if (!toonProfileTable)
            return;
        // Binding 6 is statically used on every scene draw and is not partially-bound, so
        // every mesh pipeline must point at the (lifetime-stable) toon table buffer.
        auto wire = [&](MeshShaderPipeline* p)
        {
            if (p)
                p->updateToonProfileDescriptor(toonProfileTable->getBuffer());
        };
        wire(meshShaderPipeline.get());
        wire(transparentMeshShaderPipeline.get());
        wire(wboitMeshShaderPipeline.get());
    }

    void GPUDrivenRenderer::uploadToonProfiles(vk::CommandBuffer cmd)
    {
        if (toonProfileTable)
            toonProfileTable->uploadIfDirty(cmd);
    }

    void GPUDrivenRenderer::wireWindPipelines()
    {
        // VK-1580: binding 7 (the global wind UBO) is statically used and not
        // partially-bound, so every mesh pipeline must point at the lifetime-stable
        // WindSystem buffer. Called after initVegetationSubsystems (WindSystem exists) and
        // again when the WBOIT pipeline is created; null-guards cover pipelines/systems
        // that don't exist yet.
        if (!vegetation.windSystem)
            return;
        vk::Buffer windBuffer = vegetation.windSystem->getBuffer();
        auto wire = [&](MeshShaderPipeline* p)
        {
            if (p)
                p->updateWindDescriptor(windBuffer);
        };
        wire(meshShaderPipeline.get());
        wire(transparentMeshShaderPipeline.get());
        wire(wboitMeshShaderPipeline.get());
    }

    bool GPUDrivenRenderer::isSVTActive() const
    {
        return svtManager != nullptr && svtManager->isInitialized();
    }

    void GPUDrivenRenderer::beginSVTFrame()
    {
        if (!svtManager) return;
        svtManager->markFeedbackReady();
        svtManager->beginFrameReadback();
    }

    void GPUDrivenRenderer::updateAndUploadSVT(vk::CommandBuffer cmd)
    {
        if (!svtManager) return;
        svtManager->clearFeedback(cmd); // fresh feedback for this frame's mesh draws
        svtManager->updateAndUpload(cmd, svtFrameCounter++);
        // If the image-info SSBO grew this frame (finding #2), rebind binding 5 to the new buffer before
        // the scene pass records the mesh draws. The set is UPDATE_AFTER_BIND, so this is safe here.
        if (svtManager->consumeImageInfoBufferResized())
            wireSVTPipelines();
    }

    void GPUDrivenRenderer::copySVTFeedback(vk::CommandBuffer cmd)
    {
        if (!svtManager) return;
        svtManager->copyFeedbackToStaging(cmd);
    }

    void GPUDrivenRenderer::applySVTToggle()
    {
        if (!initialized || !meshShaderPipeline)
            return;

        const bool enable = vtCache.svtEnabled;
        meshShaderPipeline->setSVTSampleEnabled(enable);
        if (transparentMeshShaderPipeline) transparentMeshShaderPipeline->setSVTSampleEnabled(enable);
        if (wboitMeshShaderPipeline) wboitMeshShaderPipeline->setSVTSampleEnabled(enable);

        recreateScenePipelinesForSVT(); // rebuild with set-1 SVT bindings + SVT_ENABLED matching the flag

        if (enable)
            ensureSVTManager();
        else
        {
            // VK-1480: restore a full-mip image on the SAME bindless slot for every SVT-registered
            // path BEFORE tearing the manager down — otherwise those textures keep only a tail-only
            // image and stay permanently blurry after SVT is disabled. Order matters: promote all,
            // then reset (reset waits out async I/O and destroys the atlases).
            if (svtManager && textureStreamManager)
            {
                for (const auto& path : svtManager->getRegisteredPaths())
                    textureStreamManager->promoteToFull(path);
            }
            svtManager.reset();
            svtTaggedIndices.clear();

            // Finding #4: resident streamed objects baked SVT-tagged (bit-31) texture indices at
            // stream-in. The mesh shaders were just recompiled WITHOUT SVT_ENABLED, which rejects those
            // tags (index >= 4096) and renders them untextured — re-resolve every resident object so it
            // picks up the now-plain bindless indices. (Enable needs no requeue: plain indices are still
            // valid under the SVT shader; the non-streaming path re-resolves every frame via updateObjects.)
            if (objectStreamManager)
                objectStreamManager->requeueActiveObjects();
        }
    }

    BoneOffsetResolver GPUDrivenRenderer::updateAnimationBones()
    {
        if (!boneMatrixManager)
        {
            return nullptr;
        }

        auto& animatorSystem = animation::RuntimeAnimatorSystem::instance();
        auto& registry = scene::EntityRegistry::getRegistry();

        auto entityView = registry.view<components::MeshComponent>();
        for (auto entity : entityView)
        {
            const auto& meshComp = entityView.get<components::MeshComponent>(entity);

            if (registry.all_of<components::PhysicsAnimationComponent>(entity))
            {
                const auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(entity);
                if (!physAnimComp.overrideBoneMatrices.empty())
                {
                    uint32_t boneCount = static_cast<uint32_t>(physAnimComp.overrideBoneMatrices.size());
                    boneMatrixManager->allocate(entity, boneCount);
                    boneMatrixManager->updateBoneMatrices(entity, physAnimComp.overrideBoneMatrices);
                    continue;
                }
            }

            // A mesh that uploads no pose this frame but keeps its allocation (animator removed,
            // init failed, empty pose) goes back to its bind pose instead of freezing in the last
            // one: the allocation stays bound because persistent mode bakes its offset into the
            // object data. resetToBindPose is a no-op for a mesh without an allocation.
            if (!meshComp.animatorRef.isValid())
            {
                boneMatrixManager->resetToBindPose(entity);
                continue;
            }

            animation::AnimatorStateMachine* animator = animatorSystem.getAnimator(entity);
            if (!animator)
            {
                animatorSystem.initializeEntityAnimator(entity, meshComp.animatorRef.resolve());
                animator = animatorSystem.getAnimator(entity);
                if (!animator)
                {
                    boneMatrixManager->resetToBindPose(entity);
                    continue;
                }
            }

            // The composed pose: overlay layers and the IK post-process included, which the base state machine's
            // own palette lacks. Physics reads the same one (VK-1851).
            const std::vector<glm::mat4>* drawnPalette = animatorSystem.findDrawnPalette(entity);
            if (!drawnPalette)
            {
                boneMatrixManager->resetToBindPose(entity);
                continue;
            }
            const std::vector<glm::mat4>& boneMatrices = *drawnPalette;

            uint32_t boneCount = static_cast<uint32_t>(boneMatrices.size());
            uint32_t boneOffset = boneMatrixManager->allocate(entity, boneCount);

            if (boneOffset != INVALID_BONE_OFFSET)
            {
                boneMatrixManager->updateBoneMatrices(entity, boneMatrices);
            }
        }

        // Defragmentation pass
        if (boneMatrixManager->shouldDefragment() || boneMatrixManager->isDefragInProgress())
        {
            auto moves = boneMatrixManager->defragStep(4);
            if (!moves.empty())
                patchBoneOffsetsInGPUData(moves);
        }

        return [this](entt::entity entity) -> uint32_t
        {
            return boneMatrixManager->getBoneOffset(entity);
        };
    }

    void GPUDrivenRenderer::patchBoneOffsetsInGPUData(const std::vector<BoneDefragResult>& moves)
    {
        if (!mergedBuffer || !mergedBuffer->isPersistentMode())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        for (const auto& move : moves)
        {
            if (!registry.valid(move.entity))
                continue;

            auto* uuidComp = registry.try_get<components::UUIDComponent>(move.entity);
            if (!uuidComp)
                continue;

            // VK-1897: every submesh of the mesh is skinned by the same bones.
            for (const StreamedSlot& streamed : mergedBuffer->getEntitySlots(uuidComp->id.getValue()))
            {
                mergedBuffer->getMutableObjectData(streamed.slot).meshletLod3.w = move.newOffset;
                mergedBuffer->markSlotDirty(streamed.slot);
            }
        }
    }

    void GPUDrivenRenderer::patchRenderTextureMaterialSlots(uint32_t imageIndex)
    {
        // Runtime (persistent) path only. The editor live-preview (non-persistent rebuild path)
        // re-derives texture indices each rebuild and is OUT OF SCOPE here — follow-up if needed.
        if (!mergedBuffer || !mergedBuffer->isPersistentMode() || !bindlessTextures)
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::MaterialComponent, components::UUIDComponent>();
        for (auto e : view)
        {
            const auto& mat = view.get<components::MaterialComponent>(e);
            if (mat.renderTextureSlotBindings.empty())
                continue;

            const auto slots = mergedBuffer->getEntitySlots(view.get<components::UUIDComponent>(e).id.getValue());
            if (slots.empty())
                continue;

            uint32_t albedoIndex = INVALID_TEXTURE_INDEX;
            for (const auto& [slotKey, binding] : mat.renderTextureSlotBindings)
            {
                if (binding.source == entt::null || !registry.valid(binding.source))
                    continue;
                const auto* rtt = registry.try_get<components::RenderTextureComponent>(binding.source);
                if (!rtt || rtt->textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                    continue;

                std::string key = "__rtt_" + std::to_string(rtt->textureId) + "__#" + std::to_string(imageIndex);
                uint32_t idx = bindlessTextures->getTextureIndex(key);
                if (idx == INVALID_TEXTURE_INDEX)
                    continue;

                if (slotKey == "albedo")
                {
                    albedoIndex = idx;
                }
                // Only the albedo slot is RTT-drivable. Any other stored key (e.g. a stale
                // "emission" binding from an older scene) is intentionally ignored.
            }
            if (albedoIndex == INVALID_TEXTURE_INDEX)
                continue;

            // VK-1897: the binding names no submesh, so it drives all of them.
            for (const StreamedSlot& streamed : slots)
            {
                mergedBuffer->getMutableObjectData(streamed.slot).textureIndices0.x = albedoIndex;
                mergedBuffer->markSlotDirty(streamed.slot);
            }
        }
    }

    void GPUDrivenRenderer::updateClusterGrid(const glm::mat4& projection, float nearPlane, float farPlane)
    {
        if (!clusterGridManager)
        {
            return;
        }

        auto extent = swapChain.getSwapchainExtent();
        lighting::ClusterCameraParams clusterCameraParams{};
        clusterCameraParams.nearPlane = nearPlane;
        clusterCameraParams.farPlane = farPlane;
        clusterCameraParams.aspectRatio = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        clusterCameraParams.screenWidth = extent.width;
        clusterCameraParams.screenHeight = extent.height;
        clusterCameraParams.projection = projection;
        clusterCameraParams.invProjection = glm::inverse(projection);
        clusterCameraParams.fovY = 2.0f * glm::degrees(std::atan(1.0f / projection[1][1]));
        clusterGridManager->updateFromCamera(clusterCameraParams);
    }

    std::pair<vk::ImageView, vk::Sampler> GPUDrivenRenderer::getHiZViewSampler() const
    {
        if (prepassHiZ && prepassHiZ->isInitialized())
            return {prepassHiZ->getHiZImageView(), prepassHiZ->getHiZSampler()};
        if (bindlessTextures && bindlessTextures->hasDefaultTexture())
            return {bindlessTextures->getDefaultImageView(), bindlessTextures->getDefaultSampler()};
        return {nullptr, nullptr};
    }

    std::pair<vk::ImageView, vk::Sampler> GPUDrivenRenderer::getPrepassHiZViewSampler() const
    {
        if (prepassHiZ && prepassHiZ->isInitialized())
            return {prepassHiZ->getHiZImageView(), prepassHiZ->getHiZSampler()};
        return {nullptr, nullptr};
    }

    vk::ImageView GPUDrivenRenderer::getPrepassNormalImageView() const
    {
        if (depthPrepass && depthPrepass->isInitialized())
            return depthPrepass->getNormalImageView();
        return nullptr;
    }

    vk::Image GPUDrivenRenderer::getPrepassNormalImage() const
    {
        if (depthPrepass && depthPrepass->isInitialized())
            return depthPrepass->getNormalImage();
        return nullptr;
    }

    vk::Image GPUDrivenRenderer::getPrepassDiffuseAlbedoImage() const
    {
        if (depthPrepass && depthPrepass->isInitialized() && depthPrepass->isAlbedoEnabled())
            return depthPrepass->getDiffuseAlbedoImage();
        return nullptr;
    }

    vk::ImageView GPUDrivenRenderer::getPrepassDiffuseAlbedoImageView() const
    {
        if (depthPrepass && depthPrepass->isInitialized() && depthPrepass->isAlbedoEnabled())
            return depthPrepass->getDiffuseAlbedoImageView();
        return nullptr;
    }

    vk::Image GPUDrivenRenderer::getPrepassSpecularAlbedoImage() const
    {
        if (depthPrepass && depthPrepass->isInitialized() && depthPrepass->isAlbedoEnabled())
            return depthPrepass->getSpecularAlbedoImage();
        return nullptr;
    }

    vk::ImageView GPUDrivenRenderer::getPrepassSpecularAlbedoImageView() const
    {
        if (depthPrepass && depthPrepass->isInitialized() && depthPrepass->isAlbedoEnabled())
            return depthPrepass->getSpecularAlbedoImageView();
        return nullptr;
    }

    void GPUDrivenRenderer::updatePipelineDescriptors()
    {
        if (lightCullingPipeline && clusterGridManager && lightBufferManager)
        {
            lightCullingPipeline->updateExternalDescriptors(
                clusterGridManager->getDescriptorSet(),
                lightBufferManager->getDescriptorSet()
            );
        }

        cullPipeline->updateDescriptors(
            mergedBuffer->getObjectBuffer(),
            cameraBuffer->getBuffer(),
            batchManager->getCombinedDrawCommandBuffer(),
            batchManager->getCombinedPerDrawDataBuffer(),
            batchManager->getCombinedDrawCountBuffer(),
            mergedBuffer->getActiveIndexBuffer()
        );

        bool hasMeshes = mergedBuffer->getObjectCount() > 0;

        if (meshShaderPipeline)
        {
            meshShaderPipeline->updateMeshletDescriptors(*meshletBuffer);
            meshShaderPipeline->updateVertexDescriptors(*mergedBuffer);
            meshShaderPipeline->updateInstanceTransformDescriptor(mergedBuffer->getInstanceTransformBuffer());
            meshShaderPipeline->updateObjectBufferDescriptor(mergedBuffer->getObjectBuffer());
        }

        if (transparentMeshShaderPipeline)
        {
            transparentMeshShaderPipeline->updateMeshletDescriptors(*meshletBuffer);
            transparentMeshShaderPipeline->updateVertexDescriptors(*mergedBuffer);
            transparentMeshShaderPipeline->updateInstanceTransformDescriptor(mergedBuffer->getInstanceTransformBuffer());
            transparentMeshShaderPipeline->updateObjectBufferDescriptor(mergedBuffer->getObjectBuffer());
        }

        if (wboitMeshShaderPipeline)
        {
            wboitMeshShaderPipeline->updateMeshletDescriptors(*meshletBuffer);
            wboitMeshShaderPipeline->updateVertexDescriptors(*mergedBuffer);
            wboitMeshShaderPipeline->updateInstanceTransformDescriptor(mergedBuffer->getInstanceTransformBuffer());
            wboitMeshShaderPipeline->updateObjectBufferDescriptor(mergedBuffer->getObjectBuffer());
        }

        // Initialize Hi-Z descriptors with prepass texture or default fallback
        {
            auto [hiZView, hiZSampler] = getHiZViewSampler();
            if (hiZView && hiZSampler)
            {
                if (meshShaderPipeline)
                    meshShaderPipeline->updateHiZDescriptor(hiZView, hiZSampler);
                if (transparentMeshShaderPipeline)
                    transparentMeshShaderPipeline->updateHiZDescriptor(hiZView, hiZSampler);
                if (wboitMeshShaderPipeline)
                    wboitMeshShaderPipeline->updateHiZDescriptor(hiZView, hiZSampler);
            }
        }

        if (meshShaderPipeline && hasMeshes)
        {
            meshShaderPipeline->updatePerDrawDescriptor(batchManager->getCombinedPerDrawDataBuffer());

            if (shadowSystem && shadowSystem->isInitialized())
            {
                meshShaderPipeline->updateShadowDescriptors(
                    shadowSystem->getShadowDataDescSet(),
                    shadowSystem->getShadowTextureDescSet());
            }
        }

        if (transparentMeshShaderPipeline && hasMeshes)
        {
            transparentMeshShaderPipeline->updatePerDrawDescriptor(batchManager->getCombinedPerDrawDataBuffer());

            if (shadowSystem && shadowSystem->isInitialized())
            {
                transparentMeshShaderPipeline->updateShadowDescriptors(
                    shadowSystem->getShadowDataDescSet(),
                    shadowSystem->getShadowTextureDescSet());
            }
        }

        if (wboitMeshShaderPipeline && hasMeshes)
        {
            wboitMeshShaderPipeline->updatePerDrawDescriptor(batchManager->getCombinedPerDrawDataBuffer());

            if (shadowSystem && shadowSystem->isInitialized())
            {
                wboitMeshShaderPipeline->updateShadowDescriptors(
                    shadowSystem->getShadowDataDescSet(),
                    shadowSystem->getShadowTextureDescSet());
            }
        }

        if (meshShaderPipeline && lightBufferManager && clusterGridManager && lightCullingPipeline)
        {
            meshShaderPipeline->updateLightingDescriptors(
                lightBufferManager->getDescriptorSet(),
                clusterGridManager->getDescriptorSet(),
                lightCullingPipeline->getDescriptorSet());
        }

        if (transparentMeshShaderPipeline && lightBufferManager && clusterGridManager && lightCullingPipeline)
        {
            transparentMeshShaderPipeline->updateLightingDescriptors(
                lightBufferManager->getDescriptorSet(),
                clusterGridManager->getDescriptorSet(),
                lightCullingPipeline->getDescriptorSet());
        }

        if (wboitMeshShaderPipeline && lightBufferManager && clusterGridManager && lightCullingPipeline)
        {
            wboitMeshShaderPipeline->updateLightingDescriptors(
                lightBufferManager->getDescriptorSet(),
                clusterGridManager->getDescriptorSet(),
                lightCullingPipeline->getDescriptorSet());
        }

        if (terrain.renderingEnabled && terrain.pipeline && terrain.meshBuffer &&
            terrain.meshBuffer->isInitialized())
        {
            terrain.pipeline->updateTerrainBufferDescriptors(*terrain.meshBuffer);
            terrain.pipeline->updateWeightMapDescriptor(terrain.meshBuffer->getWeightMapBuffer(),
                                                        terrain.meshBuffer->getHeightFieldBuffer());

            auto [hiZView, hiZSampler] = getHiZViewSampler();
            if (hiZView && hiZSampler)
                terrain.pipeline->updateHiZDescriptor(hiZView, hiZSampler);
        }

        if (shadowSystem && shadowSystem->isInitialized() && cameraBuffer)
        {
            shadowSystem->updateCameraDescriptor(cameraBuffer->getBuffer(),
                                                  static_cast<vk::DeviceSize>(sizeof(GPUCameraData)));
        }
    }

    bool GPUDrivenRenderer::registerMaterialTextures(const std::string& materialPath)
    {
        if (!initialized || !bindlessTextures || !materials.textureCache)
        {
            return false;
        }

        if (materials.registeredPaths.contains(materialPath))
        {
            return true;
        }

        mesh::ExtractedPBRValues pbrValues;

        if (material::isInstanceFile(materialPath))
        {
            auto instanceData = resource::ResourceManager::loadMaterialInstance(asset::AssetRef::fromPath(materialPath));
            if (!instanceData || !instanceData->parentMaterialRef.isValid())
            {
                vfLogWarning("GPUDrivenRenderer: Failed to load material instance: {}", materialPath);
                return false;
            }

            auto parentMatData = resource::ResourceManager::loadMaterial(instanceData->parentMaterialRef);
            if (!parentMatData)
            {
                vfLogWarning("GPUDrivenRenderer: Failed to load parent material: {}",
                              instanceData->parentMaterialRef.resolve());
                return false;
            }
            materials.loaded[instanceData->parentMaterialRef.resolve()] = parentMatData;

            pbrValues = mesh::MaterialPBRExtractor::extractPBRFromInstance(*instanceData, *parentMatData);
        }
        else
        {
            auto matData = resource::ResourceManager::loadMaterial(asset::AssetRef::fromPath(materialPath));
            if (!matData)
            {
                vfLogWarning("GPUDrivenRenderer: Failed to load material: {}", materialPath);
                return false;
            }
            materials.loaded[materialPath] = matData;

            pbrValues = mesh::MaterialPBRExtractor::extractPBRFromMaterial(*matData);
        }

        bool registered = false;

        // VK-1480: is this texture eligible to be paged by SVT? sRGB (albedo/emission) route to the
        // sRGB atlas; linear (normal/ORM/height) route to the Unorm atlas only when linear paging is
        // enabled. registerTexture then gates further on BC7 / >=512px / small-enough coarse-pin set.
        auto svtEligible = [&](const std::string& texPath, vk::Format format)
        {
            if (!svtManager || texPath.size() < 8 || !texPath.ends_with(".vfImage"))
                return false;
            if (format == vk::Format::eR8G8B8A8Srgb)
                return true;
            return vtCache.svtPageLinearMaps && format == vk::Format::eR8G8B8A8Unorm;
        };

        auto tryRegister = [&](const std::string& texPath, vk::Format format = vk::Format::eR8G8B8A8Unorm)
        {
            if (texPath.empty()) return;

            // Try mip-streaming path for .vfImage files
            if (textureStreamManager && texPath.ends_with(".vfImage"))
            {
                // VK-1480: attempt SVT registration FIRST (header read only) so the streamer can keep a
                // tiny tail-only fallback instead of the whole pyramid. On accept the stream texture's
                // bindless slot becomes the shader fallback (pad1) via setFallbackIndex.
                uint32_t tagged = INVALID_TEXTURE_INDEX;
                if (svtEligible(texPath, format))
                    tagged = svtManager->registerTexture(texPath, format == vk::Format::eR8G8B8A8Srgb);
                const bool svtAccepted = (tagged != INVALID_TEXTURE_INDEX);

                const TextureResidency residency =
                    (svtAccepted && !svtManager->keepFullFallback())
                        ? TextureResidency::TailOnly
                        : TextureResidency::Full;

                uint32_t idx = textureStreamManager->registerTexture(texPath, format, residency);
                if (idx != INVALID_TEXTURE_INDEX)
                {
                    registered = true;
                    // Only route through SVT when we can give the shader an addressable whole-image
                    // fallback slot (< 4096) as pad1. Otherwise an unresolved page would sample the
                    // white default-texture sentinel; leave the texture untagged so it takes the plain
                    // bindless path instead (VK-1480).
                    if (svtAccepted && idx < 4096u)
                    {
                        svtTaggedIndices[texPath] = tagged;
                        svtManager->setFallbackIndex(tagged & 0x7FFFFFFFu, idx);
                    }
                    else if (svtAccepted)
                    {
                        vfLogWarning("GPUDrivenRenderer: SVT fallback slot {} >= 4096 for '{}'; keeping it "
                                     "plain bindless (no SVT paging) to avoid a sentinel fallback", idx, texPath);
                    }
                    return;
                }
                // Fall through to legacy path on failure
            }

            if (!materials.textureCache->loadTexture(texPath, format))
            {
                return;
            }

            vk::ImageView view = materials.textureCache->getViewForPath(texPath);
            vk::Sampler sampler = materials.textureCache->getSamplerForPath(texPath);

            if (view && sampler)
            {
                uint32_t idx = bindlessTextures->registerTexture(texPath, view, sampler);
                registered = true;
                // Fall-through only (stream registration failed): the whole image is already resident
                // in bindless, so SVT can still page it with that slot as the fallback.
                if (svtEligible(texPath, format) && idx < 4096u)
                {
                    uint32_t tagged = svtManager->registerTexture(texPath, format == vk::Format::eR8G8B8A8Srgb);
                    if (tagged != INVALID_TEXTURE_INDEX)
                    {
                        svtTaggedIndices[texPath] = tagged;
                        svtManager->setFallbackIndex(tagged & 0x7FFFFFFFu, idx);
                    }
                }
            }
        };

        tryRegister(pbrValues.albedoTexturePath, vk::Format::eR8G8B8A8Srgb);
        tryRegister(pbrValues.normalTexturePath);
        tryRegister(pbrValues.ormTexturePath);
        tryRegister(pbrValues.metallicTexturePath);
        tryRegister(pbrValues.roughnessTexturePath);
        tryRegister(pbrValues.aoTexturePath);
        tryRegister(pbrValues.emissionTexturePath, vk::Format::eR8G8B8A8Srgb);
        tryRegister(pbrValues.heightTexturePath);

        if (registered)
        {
            materials.registeredPaths.insert(materialPath);

            registerTextureDependencies(materialPath, {
                pbrValues.albedoTexturePath,
                pbrValues.normalTexturePath,
                pbrValues.ormTexturePath,
                pbrValues.metallicTexturePath,
                pbrValues.roughnessTexturePath,
                pbrValues.aoTexturePath,
                pbrValues.emissionTexturePath,
                pbrValues.heightTexturePath
            });
        }

        return registered;
    }

    void GPUDrivenRenderer::updateHiZPyramid(vk::ImageView hiZView, vk::Sampler hiZSampler, uint32_t mipLevels)
    {
        if (!initialized)
        {
            return;
        }

        hiZMipLevels = mipLevels;

        if (cullPipeline && hiZView && hiZSampler)
        {
            cullPipeline->updateHiZDescriptor(hiZView, hiZSampler);
        }
    }

    const TextureStreamStats* GPUDrivenRenderer::getTextureStreamStats() const
    {
        if (textureStreamManager)
        {
            return &textureStreamManager->getStats();
        }
        return nullptr;
    }

    void GPUDrivenRenderer::registerTextureDependencies(const std::string& materialPath,
                                                         const std::vector<std::string>& texturePaths)
    {
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        auto matGUID = asset::AssetRef::fromPath(materialPath).getGUID();
        if (!lifecycle.isTracked(matGUID))
        {
            lifecycle.acquire(matGUID, resource::AssetType::Material);
        }
        for (const auto& texPath : texturePaths)
        {
            if (!texPath.empty())
                lifecycle.addDependency(matGUID, asset::AssetRef::fromPath(texPath).getGUID(), resource::AssetType::Texture);
        }
    }
}
