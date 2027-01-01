#include "GPUDrivenRenderer.hpp"
#include "scene/ToonProfileGpuTable.hpp" // VK-1493: complete type for getBuffer()/uploadIfDirty()
#include "scene/TextureResidencyPlan.hpp"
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
#include "../../core/TextureFileMatch.hpp"
#include "../../core/TextureReloadSource.hpp"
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
#include <chrono>
#include <unordered_map>
#include <unordered_set>

namespace render::gpudriven
{
    // VK-1334: per-thread RTT state, so concurrent recording of the main pass (Render task)
    // and an RTT pre-pass (RenderTexture task) cannot stomp on each other's overrides. Each
    // task runs to completion on one worker thread, so begin/record/end happen on the same TLS.
    namespace
    {
        thread_local vk::DescriptorSet tlsActiveCullDescriptorSet = nullptr;
        thread_local vk::DescriptorSet tlsCameraDescriptorSet = nullptr;
        thread_local bool tlsHasTerrainViewProjectionOverride = false;
        thread_local glm::mat4 tlsTerrainViewProjectionOverride{1.0f};
        thread_local uint32_t tlsRTTCullingMask = 0xFFFFFFFFu;
        // VK-1604: unambiguous "am I recording an RTT / reflection-probe view" flag. The culling
        // mask cannot answer that - its default 0xFFFFFFFF is indistinguishable from an RTT camera
        // that sees every layer. Water needs a definite answer because RTT views render into their
        // own depth image while set 9 still points at the MAIN view's color copy and depth.
        thread_local bool tlsInRTTContext = false;

        // visit(path, srgb) for each texture that the material names.
        template <typename Visit>
        void forEachTexture(const mesh::ExtractedPBRValues& pbr, const Visit& visit)
        {
            const std::pair<const std::string*, bool> textures[] = {
                {&pbr.albedoTexturePath, true}, {&pbr.normalTexturePath, false}, {&pbr.ormTexturePath, false},
                {&pbr.metallicTexturePath, false}, {&pbr.roughnessTexturePath, false}, {&pbr.aoTexturePath, false},
                {&pbr.emissionTexturePath, true}, {&pbr.heightTexturePath, false}};
            for (const auto& [path, srgb] : textures)
            {
                if (!path->empty()) visit(*path, srgb);
            }
        }

        template <typename Matches>
        bool namesTexture(const mesh::ExtractedPBRValues& pbr, const Matches& matches)
        {
            bool found = false;
            forEachTexture(pbr, [&](const std::string& path, bool) { found = found || matches(path); });
            return found;
        }
    }

    void GPUDrivenRenderer::updateScene(
        const std::vector<mesh::MeshRenderData>& opaqueObjects,
        const glm::mat4& view,
        const glm::mat4& projection,
        const glm::vec3& cameraPosition,
        std::span<const TextureView> otherTextureViews,
        float nearPlane,
        float farPlane,
        float time)
    {
        if (!initialized || !enabled)
        {
            return;
        }
        otherViews.assign(otherTextureViews.begin(), otherTextureViews.end());

        if (bindlessTextures)
        {
            bindlessTextures->onSceneUpdate();
            renderTextureSlots.onSceneUpdate([this](const std::string& key) { bindlessTextures->unregisterTexture(key); });
        }

        // Advance staging frame indices for double-buffered CPU→GPU uploads
        if (mergedBuffer)
            mergedBuffer->advanceStagingFrame();

        updateMeshStreaming(opaqueObjects);

        const MaterialDistances drawnMaterials = nearestMaterialDistances(opaqueObjects, cameraPosition, otherViews);
        registerSceneMaterialTextures(drawnMaterials);
        if (textureStreamManager)
        {
            reportMaterialDistances(drawnMaterials);
            // updateTerrain follows in this frame and bakes the RVT pages again.
            if (textureStreamManager->update()) invalidateTerrainLayerData();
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

        // VK-1418: here and not at upload. A render-texture pre-pass uploads this object list again in the next
        // frame, into staging memory the GPU may still read, so the bytes must not change.
        RenderTextureResolver renderTextureResolver = [this](rendertexture::RenderTextureId id) -> uint32_t {
            return renderTextureSlots.find(id);
        };

        ObjectResolvers resolvers{textureResolver, shaderGroupResolver, boneOffsetResolver, renderTextureResolver, time};
        mergedBuffer->updateObjects(opaqueObjects, resolvers);

        // After updateObjects: an entity destroyed since this list was made is drawn once more, with its last pose.
        if (boneMatrixManager)
        {
            const auto& registry = scene::EntityRegistry::getRegistry();
            boneMatrixManager->onSceneUpdate([&registry](entt::entity entity)
            {
                return registry.valid(entity) && registry.all_of<components::MeshComponent>(entity);
            });
        }

        // VK-1490: the selection bitmask must snapshot the SAME slot rebuild the
        // GPU consumes this frame — slots reshuffle every frame with the
        // camera-culled draw list, so writing the bits any later (e.g. at
        // SelectionMask record time) can pair stale bits with new slots and
        // highlight the wrong submeshes while the camera moves.
        if (selectionMaskPipeline && selectionMaskPipeline->isInitialized())
            selectionMaskPipeline->writeSelectionBits(mergedBuffer->getSelectedObjectSlots());

        const uint32_t objectCount = mergedBuffer->getObjectCount();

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
            const bool redrawAll = currentObjectCount != stats.totalObjects;
            // Otherwise only the pages at the changed places: entities are static by default, so one that a script or
            // physics moves is among them in every frame.
            staticCasters.update(opaqueObjects,
                [this](const std::string& meshPath) { return mergedBuffer->getDrawnMesh(meshPath); },
                [this, redrawAll](const math::AABB& place)
                {
                    if (!redrawAll) shadowSystem->invalidateWorldRegion(place.min, place.max);
                });
            if (redrawAll) shadowSystem->notifySceneChanged();
        }

        stats.totalObjects = currentObjectCount;
        // VK-1579: instance-transform total (foliage/vegetation/mesh) — bounded by MAX_GPU_INSTANCES.
        stats.totalInstances = mergedBuffer ? mergedBuffer->getInstanceCount() : 0;

        // Compute per-(batch, shaderGroup) occupancy so empty sections can skip their
        // indirect draw. The RTT/minimap view renders the same object set via the same
        // batchManager, so this single pass covers it too.
        if (batchManager && mergedBuffer)
            batchManager->recomputeOccupancy(mergedBuffer->getCPUObjectData(), mergedBuffer->getObjectCount());
    }

    void GPUDrivenRenderer::showRenderTexture(rendertexture::RenderTextureId id, vk::ImageView view,
                                              vk::Sampler sampler)
    {
        if (!bindlessTextures) return;
        renderTextureSlots.show(id, view, [this, view, sampler](const std::string& key)
            { return bindlessTextures->registerTexture(key, view, sampler); });
    }

    void GPUDrivenRenderer::releaseRenderTexture(rendertexture::RenderTextureId id)
    {
        if (!bindlessTextures) return;
        renderTextureSlots.release(id, [this](uint32_t slot)
        {
            if (bindlessTextures->hasDefaultTexture())
                bindlessTextures->updateTexture(slot, bindlessTextures->getDefaultImageView(),
                                                bindlessTextures->getDefaultSampler());
        });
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
            .time = params.time,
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
        tlsCameraDescriptorSet = ctx.cameraBuffer->getDescriptorSet();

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
        tlsCameraDescriptorSet = nullptr;
        tlsHasTerrainViewProjectionOverride = false;
        tlsRTTCullingMask = 0xFFFFFFFFu;
        tlsInRTTContext = false;
    }

    vk::DescriptorSet GPUDrivenRenderer::getThreadLocalCullDescriptorSet()
    {
        return tlsActiveCullDescriptorSet;
    }

    vk::DescriptorSet GPUDrivenRenderer::getThreadLocalCameraDescriptorSet()
    {
        return tlsCameraDescriptorSet;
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

    void GPUDrivenRenderer::updateMeshStreaming(const std::vector<mesh::MeshRenderData>& opaqueObjects)
    {
        if (!meshStreamManager)
        {
            return;
        }

        for (const auto& meshRender : opaqueObjects)
        {
            meshStreamManager->requestMesh(meshRender.meshPath);
        }

        meshStreamManager->update();
    }

    void GPUDrivenRenderer::releaseMeshAsset(const std::string& meshPath)
    {
        if (meshStreamManager)
        {
            meshStreamManager->unrequestMesh(meshPath);
        }
    }

    void GPUDrivenRenderer::releaseTextureAsset(const std::string& texturePath)
    {
        // Several of these arrive in one frame, so nothing here may ask the asset database for each texture.
        const core::TextureFileMatch file(texturePath);
        // Both colour spaces, and every spelling of the path. The path itself also when it is not loaded: a failed load
        // is forgotten then.
        std::unordered_set<core::TextureKey> keys{core::TextureKey(texturePath, true), core::TextureKey(texturePath, false)};
        if (textureStreamManager)
        {
            for (core::TextureKey& key : textureStreamManager->keysOf(file)) keys.insert(std::move(key));
        }
        if (materials.textureCache)
        {
            for (core::TextureKey& key : materials.textureCache->keysOf(file)) keys.insert(std::move(key));
        }

        for (const core::TextureKey& key : keys)
        {
            // Shaders reach the atlas through the page table, which changes with the next frame's commands.
            if (svtTaggedIndices.erase(key) > 0 && svtManager) svtManager->unregisterTexture(key.path(), key.srgb());

            if (textureStreamManager && textureStreamManager->isPinned(key)) invalidateTerrainLayerData();
            const bool streamed = textureStreamManager && textureStreamManager->releaseTexture(key);
            if (materials.textureCache) materials.textureCache->unloadTexture(key);

            const uint32_t slot = bindlessTextures ? bindlessTextures->getTextureIndex(key.text()) : INVALID_TEXTURE_INDEX;
            if (streamed || slot == INVALID_TEXTURE_INDEX) continue;

            // The cache waited for the device and destroyed its image, so the slot must not show it any more.
            if (bindlessTextures->hasDefaultTexture())
            {
                bindlessTextures->updateTexture(slot, bindlessTextures->getDefaultImageView(),
                                                bindlessTextures->getDefaultSampler());
            }
            bindlessTextures->releaseTexture(key.text());
        }

        // Invalidate any materials that used this texture so they re-register on next use. Each registered it under the
        // path that it names.
        const auto isReleased = [&keys](const std::string& path)
        {
            return std::any_of(keys.begin(), keys.end(), [&path](const core::TextureKey& key) { return key.pathView() == path; });
        };
        std::vector<std::string> materialsToInvalidate;
        for (const auto& [matPath, pbrValues] : materials.pbrCache)
        {
            if (namesTexture(pbrValues, isReleased))
            {
                materialsToInvalidate.push_back(matPath);
            }
        }
        for (const auto& matPath : materialsToInvalidate)
        {
            materials.registeredMaterials.erase(matPath);
            materials.pbrCache.erase(matPath);
        }
    }

    void GPUDrivenRenderer::releaseMaterialAsset(const std::string& materialPath)
    {
        if (materials.textureCache)
        {
            materials.textureCache->invalidateMaterialDescriptorSet(materialPath);
        }
        materials.registeredMaterials.erase(materialPath);
        materials.failedMaterials.forget(materialPath);
        materials.pbrCache.erase(materialPath);
        materials.loaded.erase(materialPath);
    }

    bool GPUDrivenRenderer::usesTextureAsset(const std::string& texturePath) const
    {
        return (textureStreamManager && textureStreamManager->usesTexture(texturePath)) ||
            (materials.textureCache && materials.textureCache->usesTexture(texturePath));
    }

    void GPUDrivenRenderer::reloadTextureAsset(core::TextureReloadSource& source)
    {
        const core::TextureFileMatch file(source.getPath());
        std::vector<core::TextureKey> streamed;
        if (textureStreamManager) streamed = textureStreamManager->keysOf(file);

        if (materials.textureCache)
        {
            const std::vector<core::TextureKey> cached = materials.textureCache->keysOf(file);
            if (materials.textureCache->reloadTexture(source)) invalidateTerrainLayerData();

            for (const core::TextureKey& key : cached)
            {
                // The mesh pipelines load a .vfImage into the cache too, but its slot is the streamer's.
                if (!bindlessTextures || (textureStreamManager && textureStreamManager->isRegistered(key))) continue;
                bindlessTextures->updateTexture(bindlessTextures->getTextureIndex(key.text()),
                                                materials.textureCache->getView(key),
                                                materials.textureCache->getSampler(key));
            }
        }

        if (textureStreamManager)
        {
            textureStreamManager->forgetFailed(source.getPath());
            for (const core::TextureKey& key : streamed)
            {
                // The RVT pages hold the old one's pixels.
                if (textureStreamManager->isPinned(key)) invalidateTerrainLayerData();
                textureStreamManager->reloadTexture(key);
                renewSVTRegistration(key);
            }
        }

        // The materials ask for their textures again: one that could not be loaded gets another try, and SVT may page
        // a file it refused before.
        for (const auto& [materialPath, pbrValues] : materials.pbrCache)
        {
            if (namesTexture(pbrValues, [&source](const std::string& path) { return source.matches(path); }))
            {
                materials.registeredMaterials.erase(materialPath);
            }
        }

        if (shadowSystem) shadowSystem->notifySceneChanged(); // alpha-masked casters
    }

    void GPUDrivenRenderer::renewSVTRegistration(const core::TextureKey& key)
    {
        // Materials sample the atlas their tag points at. Image ids are reused, so an old tag must not survive.
        if (!svtManager || svtTaggedIndices.erase(key) == 0) return;
        svtManager->unregisterTexture(key.path(), key.srgb());
        registerMaterialTexture(key);
    }

    GPUDrivenRenderer::MaterialDistances GPUDrivenRenderer::nearestMaterialDistances(
        const std::vector<mesh::MeshRenderData>& opaqueObjects, const glm::vec3& cameraPosition,
        std::span<const TextureView> views)
    {
        MaterialDistances nearest;
        const auto add = [&nearest](const std::string& materialPath, float distance)
        {
            if (materialPath.empty()) return;
            const auto [it, isNew] = nearest.try_emplace(materialPath, distance);
            if (!isNew) it->second = std::min(it->second, distance);
        };
        for (const auto& meshRender : opaqueObjects)
        {
            const float distance = nearestDetailDistance(meshRender.modelMatrix, meshRender.effectiveInstanceTransforms(),
                                                         meshRender.renderLayer, cameraPosition, views);
            add(meshRender.defaultMaterialPath, distance);
            for (const auto& [submeshName, subMat] : meshRender.submeshMaterials) add(subMat.materialPath, distance);
        }
        return nearest;
    }

    void GPUDrivenRenderer::reportMaterialDistances(const MaterialDistances& drawnMaterials)
    {
        for (const auto& [materialPath, distance] : drawnMaterials)
        {
            const auto it = materials.pbrCache.find(std::string(materialPath));
            if (it == materials.pbrCache.end()) continue;
            forEachTexture(it->second, [this, distance](const std::string& path, bool srgb)
            {
                textureStreamManager->reportUse(core::TextureKey(path, srgb), distance);
            });
        }
    }

    void GPUDrivenRenderer::registerSceneMaterialTextures(const MaterialDistances& drawnMaterials)
    {
        for (const auto& [materialPath, distance] : drawnMaterials) registerMaterialTextures(std::string(materialPath));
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

            // Several threads ask at once, so this only reads: registerSceneMaterialTextures made the entry.
            const auto it = materials.pbrCache.find(materialPath);
            if (it == materials.pbrCache.end()) return INVALID_TEXTURE_INDEX;
            const auto& pbrValues = it->second;

            const std::string* texPath = nullptr;
            switch (slot)
            {
            case TextureSlotType::Albedo: texPath = &pbrValues.albedoTexturePath;
                break;
            case TextureSlotType::Normal: texPath = &pbrValues.normalTexturePath;
                break;
            case TextureSlotType::ORM: texPath = &pbrValues.ormTexturePath;
                break;
            case TextureSlotType::Metallic: texPath = &pbrValues.metallicTexturePath;
                break;
            case TextureSlotType::Roughness: texPath = &pbrValues.roughnessTexturePath;
                break;
            case TextureSlotType::AO: texPath = &pbrValues.aoTexturePath;
                break;
            case TextureSlotType::Emission: texPath = &pbrValues.emissionTexturePath;
                break;
            case TextureSlotType::Height: texPath = &pbrValues.heightTexturePath;
                break;
            default: return INVALID_TEXTURE_INDEX;
            }

            if (texPath->empty())
            {
                return INVALID_TEXTURE_INDEX;
            }
            const core::TextureKey key(*texPath, slot == TextureSlotType::Albedo || slot == TextureSlotType::Emission);

            // VK-1209: SVT-backed textures resolve to their bit-31-tagged index so the mesh shader
            // pages them through the SVT page table instead of sampling the bindless slot directly.
            if (svtManager)
            {
                auto sit = svtTaggedIndices.find(key);
                if (sit != svtTaggedIndices.end())
                    return sit->second;
            }

            return bindlessTextures->getTextureIndex(key.text());
        };
    }

    void GPUDrivenRenderer::ensureSVTManager()
    {
        if (!vtCache.svtEnabled || !bindlessTextures || svtManager)
            return;

        SVTManager::Config cfg;
        cfg.poolBudgetMB = vtCache.svtPoolBudgetMB;
        cfg.pagesPerFrame = vtCache.pagesPerFrame;
        cfg.evictionAgeFrames = vtCache.evictionAgeFrames;
        cfg.pageLinearMaps = vtCache.svtPageLinearMaps; // VK-1480: create the Unorm pool too
        try
        {
            auto created = std::make_unique<SVTManager>(device);
            created->init(cfg);
            svtManager = std::move(created);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("SVT: not created, material textures are not paged until it is switched on again: {}", e.what());
        }
    }

    bool GPUDrivenRenderer::registerSVTAtlas(uint32_t poolId)
    {
        if (svtManager->getAtlasBindlessIndex(poolId) != 0u)
            return true;
        const vt::VTPhysicalPool* pool = svtManager->getPool(poolId);
        if (!pool)
            return false;

        // UE5-style: each pool's BC7 atlas lives in the bindless heap; its slot is baked into
        // every owning image's info (pad0). Pool 0 = sRGB (albedo/emission), 1 = Unorm (data maps).
        const char* atlasKey = (poolId == 0) ? "__svt_atlas_srgb__" : "__svt_atlas_unorm__";
        const uint32_t atlasIdx = bindlessTextures->registerTexture(
            atlasKey, pool->planeView(0), pool->getSampler());
        if (atlasIdx == INVALID_TEXTURE_INDEX)
            return false;
        // VK-1482 finding #1: registerTexture dedups by path and returns the pre-existing slot
        // WITHOUT re-writing the descriptor. On an SVT disable->re-enable the old atlas view was
        // destroyed, so force the slot onto the freshly-created pool's view/sampler. Safe here: no
        // image names the slot before its pool has an atlas, and the last of the old frames ended
        // when the toggle recreated the pipelines.
        bindlessTextures->updateTexture(atlasIdx, pool->planeView(0), pool->getSampler());
        svtManager->setAtlasBindlessIndex(poolId, atlasIdx);
        return true;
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

    void GPUDrivenRenderer::recordSceneUploads(vk::CommandBuffer cmd)
    {
        if (!initialized) return;

        cameraBuffer->recordUpload(cmd);
        if (clusterGridManager) clusterGridManager->uploadToGPU(cmd);
        if (vegetation.windSystem) vegetation.windSystem->recordUpload(cmd);
        if (terrain.pipeline) terrain.pipeline->recordUploads(cmd);
        if (water.meshBuffer) water.meshBuffer->recordUpload(cmd);
        if (water.pipeline) water.pipeline->recordDummyParams(cmd);
        if (water.refractionResources) water.refractionResources->recordUpload(cmd);
        if (water.causticsResources) water.causticsResources->recordUpload(cmd);
        if (billboard.bufferManager) billboard.bufferManager->recordUpload(cmd);
    }

    void GPUDrivenRenderer::recordLightCounts(vk::CommandBuffer cmd)
    {
        if (initialized && lightBufferManager) lightBufferManager->uploadCounts(cmd);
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

        ensureSVTManager();
        const bool enable = vtCache.svtEnabled && svtManager;
        meshShaderPipeline->setSVTSampleEnabled(enable);
        if (transparentMeshShaderPipeline) transparentMeshShaderPipeline->setSVTSampleEnabled(enable);
        if (wboitMeshShaderPipeline) wboitMeshShaderPipeline->setSVTSampleEnabled(enable);

        recreateScenePipelinesForSVT(); // rebuild with set-1 SVT bindings + SVT_ENABLED matching the flag

        if (enable)
        {
            wireSVTPipelines();
            materials.registeredMaterials.clear(); // they offer their textures to SVT when they register again
        }
        else
        {
            // VK-1480: a tail-only texture streams its other mips again, on the slot it has.
            if (textureStreamManager)
            {
                for (const auto& [key, tagged] : svtTaggedIndices)
                    textureStreamManager->registerTexture(key, TextureResidency::Full);
            }
            svtManager.reset(); // waits out async I/O and destroys the atlases
            svtTaggedIndices.clear();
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

        const auto uploadPose = [this](entt::entity entity, const std::vector<glm::mat4>& pose)
        {
            if (boneMatrixManager->allocate(entity, static_cast<uint32_t>(pose.size())) != INVALID_BONE_OFFSET)
            {
                boneMatrixManager->updateBoneMatrices(entity, pose);
            }
        };

        auto entityView = registry.view<components::MeshComponent>();
        for (auto entity : entityView)
        {
            const auto& meshComp = entityView.get<components::MeshComponent>(entity);

            if (registry.all_of<components::PhysicsAnimationComponent>(entity))
            {
                const auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(entity);
                if (!physAnimComp.overrideBoneMatrices.empty())
                {
                    uploadPose(entity, physAnimComp.overrideBoneMatrices);
                    continue;
                }
            }

            // A mesh that uploads no pose this frame but keeps its allocation (animator removed,
            // init failed, empty pose) goes back to its bind pose instead of freezing in the last
            // one. resetToBindPose is a no-op for a mesh without an allocation.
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
            uploadPose(entity, *drawnPalette);
        }

        return [this](entt::entity entity) -> uint32_t
        {
            return boneMatrixManager->getBoneOffset(entity);
        };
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

        rewriteGeometryDescriptors();

        if (meshShaderPipeline)
        {
            meshShaderPipeline->updateInstanceTransformDescriptor(mergedBuffer->getInstanceTransformBuffer());
            meshShaderPipeline->updateObjectBufferDescriptor(mergedBuffer->getObjectBuffer());
        }

        if (transparentMeshShaderPipeline)
        {
            transparentMeshShaderPipeline->updateInstanceTransformDescriptor(mergedBuffer->getInstanceTransformBuffer());
            transparentMeshShaderPipeline->updateObjectBufferDescriptor(mergedBuffer->getObjectBuffer());
        }

        if (wboitMeshShaderPipeline)
        {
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

    void GPUDrivenRenderer::rewriteGeometryDescriptors()
    {
        for (MeshShaderPipeline* pipeline : {meshShaderPipeline.get(), transparentMeshShaderPipeline.get(),
                                             wboitMeshShaderPipeline.get()})
        {
            if (!pipeline) continue;
            pipeline->updateMeshletDescriptors(*meshletBuffer);
            pipeline->updateVertexDescriptors(*mergedBuffer);
        }

        if (terrain.renderingEnabled && terrain.pipeline && terrain.meshBuffer &&
            terrain.meshBuffer->isInitialized())
        {
            terrain.pipeline->updateTerrainBufferDescriptors(*terrain.meshBuffer);
            terrain.pipeline->updateWeightMapDescriptor(terrain.meshBuffer->getWeightMapBuffer(),
                                                        terrain.meshBuffer->getHeightFieldBuffer());
        }
    }

    uint32_t GPUDrivenRenderer::resolveTextureSlot(const core::TextureKey& key, TextureResidency residency)
    {
        if (!bindlessTextures) return INVALID_TEXTURE_INDEX;
        if (textureStreamManager && key.text().ends_with(".vfImage"))
            return textureStreamManager->registerTexture(key, residency);

        const uint32_t known = bindlessTextures->getTextureIndex(key.text());
        if (known != INVALID_TEXTURE_INDEX) return known;
        if (!materials.textureCache || !materials.textureCache->loadTexture(key)) return INVALID_TEXTURE_INDEX;
        return bindlessTextures->registerTexture(key.text(), materials.textureCache->getView(key),
                                                 materials.textureCache->getSampler(key));
    }

    bool GPUDrivenRenderer::registerMaterialTexture(const core::TextureKey& key)
    {
        // VK-1480: sRGB maps go to the sRGB atlas, linear ones to the Unorm atlas when linear paging is on. SVT itself
        // then refuses what is too small or not BC7.
        const bool mayPage = svtManager && textureStreamManager && key.text().ends_with(".vfImage") &&
            (key.srgb() || vtCache.svtPageLinearMaps);

        // The slot comes first: a file that cannot be read is stopped by its retry time, and SVT does not open it.
        const uint32_t slot = resolveTextureSlot(key, mayPage ? TextureResidency::TailOnly : TextureResidency::Full);
        if (slot == INVALID_TEXTURE_INDEX) return false;
        if (!mayPage) return true;

        uint32_t tagged = svtManager->registerTexture(key.path(), key.srgb());
        if (tagged != INVALID_TEXTURE_INDEX && !registerSVTAtlas(key.srgb() ? 0u : 1u))
        {
            svtManager->unregisterTexture(key.path(), key.srgb());
            tagged = INVALID_TEXTURE_INDEX;
        }
        if (tagged != INVALID_TEXTURE_INDEX)
        {
            svtTaggedIndices[key] = tagged;
            svtManager->setFallbackIndex(tagged & ~SVT_TAG_BIT, slot);
        }
        // SVT refused it, or the debug option wants the whole image as the fallback.
        if (tagged == INVALID_TEXTURE_INDEX || svtManager->keepFullFallback())
            textureStreamManager->registerTexture(key, TextureResidency::Full);
        return true;
    }

    void GPUDrivenRenderer::registerMaterialTextures(const std::string& materialPath)
    {
        if (!initialized || !bindlessTextures || !materials.textureCache)
        {
            return;
        }

        if (const auto known = materials.registeredMaterials.find(materialPath);
            known != materials.registeredMaterials.end())
        {
            std::erase_if(known->second, [this](const core::TextureKey& key) { return registerMaterialTexture(key); });
            return;
        }

        materials.pbrCache.try_emplace(materialPath); // empty values as long as it cannot be loaded
        const auto now = std::chrono::steady_clock::now();
        if (materials.failedMaterials.blocked(materialPath, now)) return;

        mesh::ExtractedPBRValues pbrValues;
        if (!loadMaterialValues(materialPath, pbrValues))
        {
            materials.failedMaterials.failed(materialPath, now);
            return;
        }
        materials.failedMaterials.forget(materialPath);

        std::vector<core::TextureKey> missing;
        std::vector<std::string> texturePaths;
        forEachTexture(pbrValues, [&](const std::string& path, bool srgb)
        {
            texturePaths.push_back(path);
            core::TextureKey key(path, srgb);
            if (!registerMaterialTexture(key)) missing.push_back(std::move(key));
        });
        materials.registeredMaterials.emplace(materialPath, std::move(missing));
        if (!texturePaths.empty()) registerTextureDependencies(materialPath, texturePaths);

        materials.pbrCache.insert_or_assign(materialPath, std::move(pbrValues));
    }

    bool GPUDrivenRenderer::loadMaterialValues(const std::string& materialPath, mesh::ExtractedPBRValues& out)
    {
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

            out = mesh::MaterialPBRExtractor::extractPBRFromInstance(*instanceData, *parentMatData);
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

            out = mesh::MaterialPBRExtractor::extractPBRFromMaterial(*matData);
        }
        out.materialPath = materialPath;
        return true;
    }

    void GPUDrivenRenderer::updateHiZPyramid(vk::ImageView hiZView, vk::Sampler hiZSampler, uint32_t mipLevels,
                                             uint32_t generation)
    {
        if (!initialized)
        {
            return;
        }

        hiZMipLevels = mipLevels;

        if (cullPipeline && hiZView && hiZSampler)
        {
            cullPipeline->updateHiZDescriptor(hiZView, hiZSampler, generation);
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
