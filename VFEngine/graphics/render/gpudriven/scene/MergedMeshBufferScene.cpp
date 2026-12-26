#include "MergedMeshBuffer.hpp"
#include "../../mesh/MeshTypes.hpp"
#include "resource/ResourceManager.hpp"
#include "asset/AssetRef.hpp"
#include "print/Log.hpp"
#include "threading/JobSystem.hpp"
#include <material/MaterialInstanceTypes.hpp>
#include <material/MaterialParameterSet.hpp>
#include <material/TerrainBlendCurve.hpp> // VK-1620: packTerrainBlendParams

#include <algorithm>
#include <cmath>
#include <cstring>
#include <atomic>

namespace render::gpudriven
{
    namespace
    {
        void resolveTextureIndices(GPUObjectData& obj, const std::string& materialPath,
                                   const TextureIndexResolver& textureResolver)
        {
            if (textureResolver && !materialPath.empty())
            {
                obj.textureIndices0 = glm::uvec4(
                    textureResolver(materialPath, TextureSlotType::Albedo),
                    textureResolver(materialPath, TextureSlotType::Normal),
                    textureResolver(materialPath, TextureSlotType::ORM),
                    textureResolver(materialPath, TextureSlotType::Metallic)
                );
                obj.textureIndices1 = glm::uvec4(
                    textureResolver(materialPath, TextureSlotType::Roughness),
                    textureResolver(materialPath, TextureSlotType::AO),
                    textureResolver(materialPath, TextureSlotType::Emission),
                    textureResolver(materialPath, TextureSlotType::Height)
                );
            }
            else
            {
                obj.textureIndices0 = glm::uvec4(INVALID_TEXTURE_INDEX);
                obj.textureIndices1 = glm::uvec4(INVALID_TEXTURE_INDEX);
            }
        }

        // VK-1582: near edge of the dither fade band (squared), read by the task shader
        // as uintBitsToFloat(obj.instanceData.y). 0 = no near fade. end^2 lives in aabbMin.w.
        // Both instanced paths of updateObjects call it; the one for large scenes once left it out.
        void writeStartFade(GPUObjectData& obj, const mesh::MeshRenderData& meshRender)
        {
            const float startFadeSq = meshRender.startFadeDistance > 0.0f
                ? meshRender.startFadeDistance * meshRender.startFadeDistance : 0.0f;
            std::memcpy(&obj.instanceData.y, &startFadeSq, sizeof(float));
        }
    }

    void MergedMeshBuffer::populateLODData(GPUObjectData& obj,
                                           const mesh::MeshRenderData& meshRender,
                                           const SubmeshLocation& submeshLoc,
                                           const BoneOffsetResolver& boneOffsetResolver)
    {
        for (uint32_t i = 0; i < LOD_LEVEL_COUNT; ++i)
        {
            glm::uvec4& lodData = (i == 0) ? obj.lod0Data
                                  : (i == 1) ? obj.lod1Data
                                  : (i == 2) ? obj.lod2Data
                                  : obj.lod3Data;
            lodData = glm::uvec4(
                submeshLoc.lods[i].vertexOffset,
                submeshLoc.lods[i].indexOffset,
                submeshLoc.lods[i].indexCount,
                submeshLoc.lods[i].vertexCount
            );
        }

        obj.meshletLod0 = glm::uvec4(
            submeshLoc.meshletLods[0].meshletOffset,
            submeshLoc.meshletLods[0].meshletCount,
            submeshLoc.meshletLods[0].baseVertexOffset, 0);
        obj.meshletLod1 = glm::uvec4(
            submeshLoc.meshletLods[1].meshletOffset,
            submeshLoc.meshletLods[1].meshletCount,
            submeshLoc.meshletLods[1].baseVertexOffset, 0);
        obj.meshletLod2 = glm::uvec4(
            submeshLoc.meshletLods[2].meshletOffset,
            submeshLoc.meshletLods[2].meshletCount,
            submeshLoc.meshletLods[2].baseVertexOffset, 0);

        uint32_t boneOffset = INVALID_BONE_OFFSET;
        if (boneOffsetResolver && meshRender.entity != entt::null)
            boneOffset = boneOffsetResolver(meshRender.entity);

        obj.meshletLod3 = glm::uvec4(
            submeshLoc.meshletLods[3].meshletOffset,
            submeshLoc.meshletLods[3].meshletCount,
            submeshLoc.meshletLods[3].baseVertexOffset,
            boneOffset);

        float bias = meshRender.lodBias;
        obj.lodThresholds = glm::vec4(
            LOD_THRESHOLD_0 * std::pow(2.0f, -bias),
            LOD_THRESHOLD_1 * std::pow(2.0f, -bias),
            LOD_THRESHOLD_2 * std::pow(2.0f, -bias),
            bias);
    }

    std::string MergedMeshBuffer::resolveMaterialProperties(GPUObjectData& obj,
                                                             const mesh::MeshRenderData& meshRender,
                                                             const SubmeshLocation& submeshLoc)
    {
        const auto* subMat = meshRender.getMaterialForSubmesh(submeshLoc.submeshName);
        std::string materialPath;

        if (subMat)
        {
            obj.albedo = subMat->albedo;
            obj.iblParams = glm::vec4(subMat->iblDiffuse, subMat->iblSpecular, subMat->alphaCutoff, 0.0f);
            obj.materialParams = glm::vec4(subMat->metallic, subMat->roughness, subMat->ao, subMat->emission);
            materialPath = subMat->materialPath;
        }
        else
        {
            obj.albedo = meshRender.albedo;
            materialPath = meshRender.defaultMaterialPath;

            float iblDiffuse = 1.0f, iblSpecular = 0.5f, alphaCutoff = 0.5f;
            if (!materialPath.empty())
            {
                auto it = pbrCache.find(materialPath);
                if (it == pbrCache.end())
                {
                    // Sequential-only path: the parallel phase pre-populates
                    // pbrCache so this branch is never taken concurrently.
                    it = pbrCache.emplace(materialPath,
                                          mesh::MaterialPBRExtractor::extractPBRFromPath(materialPath)).first;
                }
                iblDiffuse = it->second.iblDiffuse;
                iblSpecular = it->second.iblSpecular;
                alphaCutoff = it->second.alphaCutoff;
            }
            obj.iblParams = glm::vec4(iblDiffuse, iblSpecular, alphaCutoff, 0.0f);
            obj.materialParams = glm::vec4(meshRender.metallic, meshRender.roughness, meshRender.ao,
                                           meshRender.emission);
        }

        return materialPath;
    }

    void MergedMeshBuffer::applyDynamicEmission(GPUObjectData& obj, const std::string& materialPath, float time)
    {
        std::string effectiveMaterialPath = materialPath;
        const mesh::MaterialPBRExtractor::ParameterOverrides* paramOverrides = nullptr;
        if (material::isInstanceFile(materialPath))
        {
            auto overrideIt = instanceOverrideCache.find(materialPath);
            if (overrideIt != instanceOverrideCache.end() && !overrideIt->second.empty())
            {
                paramOverrides = &overrideIt->second;
            }

            auto cacheIt = instanceToParentCache.find(materialPath);
            if (cacheIt != instanceToParentCache.end())
            {
                effectiveMaterialPath = cacheIt->second;
            }
            else
            {
                // Sequential-only path: the parallel phase pre-populates
                // instanceToParentCache so this branch is never taken concurrently.
                auto instanceData = resource::ResourceManager::loadMaterialInstance(asset::AssetRef::fromPath(materialPath));
                if (instanceData && instanceData->parentMaterialRef.isValid())
                {
                    effectiveMaterialPath = instanceData->parentMaterialRef.resolve();
                    instanceToParentCache[materialPath] = effectiveMaterialPath;
                }
            }
        }

        if (effectiveMaterialPath.empty()) return;

        auto matData = resource::ResourceManager::loadMaterial(asset::AssetRef::fromPath(effectiveMaterialPath));
        if (matData)
        {
            const auto* outputNode = matData->graph.findOutputNode();
            if (outputNode)
            {
                float dynamicEmission = mesh::MaterialPBRExtractor::evaluateEmissionStrength(
                    matData->graph, outputNode->id, time, paramOverrides);
                if (dynamicEmission != 0.0f)
                    obj.materialParams.w = dynamicEmission;
            }
        }
    }

    void MergedMeshBuffer::populateObjectData(GPUObjectData& obj,
                                              const mesh::MeshRenderData& meshRender,
                                              const SubmeshLocation& submeshLoc,
                                              const ObjectResolvers& resolvers)
    {
        obj.modelMatrix = meshRender.modelMatrix;
        float drawDistSq = meshRender.maxDrawDistance > 0.0f
            ? meshRender.maxDrawDistance * meshRender.maxDrawDistance : 0.0f;
        obj.aabbMin = glm::vec4(submeshLoc.aabbMin, drawDistSq);
        obj.aabbMax = glm::vec4(submeshLoc.aabbMax, 0.0f);

        populateLODData(obj, meshRender, submeshLoc, resolvers.boneOffsetResolver);

        std::string materialPath = resolveMaterialProperties(obj, meshRender, submeshLoc);

        if (!materialPath.empty() && resolvers.time > 0.0f)
            applyDynamicEmission(obj, materialPath, resolvers.time);

        resolveTextureIndices(obj, materialPath, resolvers.textureResolver);

        // VK-1418: a render texture on the albedo slot replaces the material's own texture. The binding names no
        // submesh, so it drives all of them. The material's texture stays while the feed has no image yet.
        if (meshRender.albedoRenderTexture != rendertexture::INVALID_RENDER_TEXTURE_ID && resolvers.renderTextureResolver)
        {
            const uint32_t feedIndex = resolvers.renderTextureResolver(meshRender.albedoRenderTexture);
            if (feedIndex != INVALID_TEXTURE_INDEX)
                obj.textureIndices0.x = feedIndex;
        }

        const auto* subMat = meshRender.getMaterialForSubmesh(submeshLoc.submeshName);
        obj.flags = 0;
        if (subMat)
        {
            switch (subMat->blendMode)
            {
            case 1: obj.flags |= ObjectFlags::AlphaMask; break;
            case 2: obj.flags |= ObjectFlags::Translucent; break;
            case 3: obj.flags |= ObjectFlags::Translucent | ObjectFlags::AdditiveBlend; break;
            case 4: obj.flags |= ObjectFlags::Translucent | ObjectFlags::MultiplyBlend; break;
            default: break;
            }

            if (subMat->blendMode >= 2)
            {
                obj.albedo.a = subMat->opacity;
            }
        }
        else if (!materialPath.empty())
        {
            auto it = pbrCache.find(materialPath);
            if (it != pbrCache.end())
            {
                switch (static_cast<uint8_t>(it->second.blendMode))
                {
                case 1: obj.flags |= ObjectFlags::AlphaMask; break;
                case 2: obj.flags |= ObjectFlags::Translucent; break;
                case 3: obj.flags |= ObjectFlags::Translucent | ObjectFlags::AdditiveBlend; break;
                case 4: obj.flags |= ObjectFlags::Translucent | ObjectFlags::MultiplyBlend; break;
                default: break;
                }

                if (material::isTransparentBlendMode(it->second.blendMode))
                {
                    obj.albedo.a = it->second.opacity;
                }
            }
        }

        if (meshRender.isStatic)
            obj.flags |= ObjectFlags::ShadowStatic;

        float scaleX = glm::length(glm::vec3(obj.modelMatrix[0]));
        float scaleY = glm::length(glm::vec3(obj.modelMatrix[1]));
        float scaleZ = glm::length(glm::vec3(obj.modelMatrix[2]));
        constexpr float uniformScaleEpsilon = 0.001f;
        if (std::abs(scaleX - scaleY) < uniformScaleEpsilon &&
            std::abs(scaleY - scaleZ) < uniformScaleEpsilon)
        {
            obj.flags |= ObjectFlags::UniformScale;
        }

        // VK-1415: pack the render-layer index (0-31) into flags bits 18-22.
        obj.flags |= (meshRender.renderLayer & ObjectFlags::LayerMask) << ObjectFlags::LayerShift;

        // VK-1493: pack toon shading model + profile index into flags bits 23-31.
        // Both values are pre-resolved on the main thread (subMat or the pbrCache
        // fallback), so this stays a pure read — safe in the parallel object phase.
        {
            uint8_t shadingModel = 0;
            uint8_t toonProfileIndex = 0;
            if (subMat)
            {
                shadingModel = subMat->shadingModel;
                toonProfileIndex = subMat->toonProfileIndex;
            }
            else if (!materialPath.empty())
            {
                auto it = pbrCache.find(materialPath);
                if (it != pbrCache.end())
                {
                    shadingModel = it->second.shadingModel;
                    toonProfileIndex = it->second.toonProfileIndex;
                }
            }
            ObjectFlags::packShadingFlags(obj.flags, shadingModel, toonProfileIndex);
        }

        // VK-1580: set the foliage-wind gate bit (bit 8) when the material opts in.
        // Pre-resolved on the main thread (subMat or the pbrCache fallback), so this
        // stays a pure read — safe in the parallel object phase.
        {
            bool receiveWind = false;
            if (subMat)
            {
                receiveWind = subMat->receiveWind;
            }
            else if (!materialPath.empty())
            {
                auto it = pbrCache.find(materialPath);
                if (it != pbrCache.end())
                {
                    receiveWind = it->second.receiveWind;
                }
            }
            if (receiveWind)
            {
                obj.flags |= ObjectFlags::FoliageWind;
            }
        }

        obj.availableLODMask = submeshLoc.getAvailableLODMask();
        obj.shaderGroupIndex = (resolvers.shaderGroupResolver && !materialPath.empty())
                                   ? resolvers.shaderGroupResolver(materialPath) : 0;

        obj.instanceData = glm::uvec4(INVALID_TEXTURE_INDEX, 0, 0, 0);

        // VK-1620: mesh-into-terrain blending. Same pre-resolved read as the wind gate above, but
        // this one also carries parameters, packed as two halfs into instanceData.z — which is why
        // it must come AFTER the reset on the line above, not before it.
        {
            bool blendToTerrain = false;
            float band = material::DEFAULT_TERRAIN_BLEND_BAND;
            float contrast = material::DEFAULT_TERRAIN_BLEND_CONTRAST;
            if (subMat)
            {
                blendToTerrain = subMat->blendToTerrain;
                band = subMat->terrainBlendBand;
                contrast = subMat->terrainBlendContrast;
            }
            else if (!materialPath.empty())
            {
                auto it = pbrCache.find(materialPath);
                if (it != pbrCache.end())
                {
                    blendToTerrain = it->second.blendToTerrain;
                    band = it->second.terrainBlendBand;
                    contrast = it->second.terrainBlendContrast;
                }
            }
            if (blendToTerrain)
            {
                obj.flags |= ObjectFlags::BlendToTerrain;
                obj.instanceData.z = material::packTerrainBlendParams(band, contrast);
            }
        }

        // VK-1594: HLOD proxy tier-handoff dither. instanceData.x is the only free lane
        // (.y = VK-1582 fade, .z = VK-1620 blend params, .w = instanceOffset). Tagged with
        // 0x0001 in the high half so the cull shader can tell it apart from the
        // INVALID_TEXTURE_INDEX reset above, and so an alpha of exactly 0 (fully visible) is
        // still distinguishable from "no fade set". Must match gpu_cull_lod.glsl.
        if (meshRender.hlodCrossfadeAlpha >= 0.0f)
        {
            const float clamped = std::clamp(meshRender.hlodCrossfadeAlpha, 0.0f, 1.0f);
            const uint32_t alphaByte = static_cast<uint32_t>(clamped * 255.0f + 0.5f) & 0xFFu;
            obj.instanceData.x = (0x0001u << 16) | alphaByte;
        }
    }

    void MergedMeshBuffer::updateObjectsSequential(const std::vector<mesh::MeshRenderData>& renderData,
                                                    const ObjectResolvers& resolvers)
    {
        for (const auto& meshRender : renderData)
        {
            auto meshIt = meshPathToIndex.find(meshRender.meshPath);
            if (meshIt == meshPathToIndex.end()) continue;

            const auto& meshInfo = registeredMeshes[meshIt->second];

            const auto& insts = meshRender.effectiveInstanceTransforms(); // #9: cache view or owned
            if (!insts.empty())
            {
                uint32_t instanceCount = static_cast<uint32_t>(insts.size());

                for (uint32_t subIdx = 0; subIdx < meshInfo.submeshCount; ++subIdx)
                {
                    if (meshRender.submeshIndex >= 0 &&
                        subIdx != static_cast<uint32_t>(meshRender.submeshIndex))
                        continue;

                    const auto& submeshLoc = allSubmeshLocations[meshInfo.firstSubmeshIndex + subIdx];
                    if (!submeshLoc.hasRenderableLOD()) continue;

                    if (currentObjectCount >= maxObjectCount)
                    {
                        objectLimitHit = true;
                        return;
                    }
                    if (currentInstanceCount + instanceCount > maxInstanceCount)
                    {
                        instanceLimitHit = true;
                        return;
                    }

                    GPUObjectData& obj = cpuObjectData[currentObjectCount];
                    populateObjectData(obj, meshRender, submeshLoc, resolvers);
                    obj.entityId = currentObjectCount;

                    obj.modelMatrix = insts[0].modelMatrix;

                    std::memcpy(&obj.aabbMax.w, &instanceCount, sizeof(uint32_t));
                    obj.instanceData.w = currentInstanceCount; // instanceOffset
                    writeStartFade(obj, meshRender);
                    obj.flags |= ObjectFlags::Instanced;

                    for (uint32_t i = 0; i < instanceCount; ++i)
                    {
                        auto& inst = cpuInstanceTransforms[currentInstanceCount + i];
                        inst.modelMatrix = insts[i].modelMatrix;
                        inst.albedoOverride = insts[i].albedo;
                        inst.pbrOverride = insts[i].pbrParams;
                        inst.iblOverride = insts[i].iblParams;
                    }
                    currentInstanceCount += instanceCount;

                    if (obj.shaderGroupIndex == SHADER_GROUP_TRANSPARENT)
                        transparentObjectCount++;
                    recordSelectedSlot(meshRender.entity, currentObjectCount); // VK-1490
                    currentObjectCount++;
                }
                continue;
            }

            for (uint32_t subIdx = 0; subIdx < meshInfo.submeshCount; ++subIdx)
            {
                if (meshRender.submeshIndex >= 0 &&
                    subIdx != static_cast<uint32_t>(meshRender.submeshIndex))
                    continue;

                const auto& submeshLoc = allSubmeshLocations[meshInfo.firstSubmeshIndex + subIdx];
                if (!submeshLoc.hasRenderableLOD()) continue;

                if (currentObjectCount >= maxObjectCount)
                {
                    objectLimitHit = true;
                    return;
                }

                GPUObjectData& obj = cpuObjectData[currentObjectCount];
                populateObjectData(obj, meshRender, submeshLoc, resolvers);
                obj.entityId = currentObjectCount;

                uint32_t one = 1;
                std::memcpy(&obj.aabbMax.w, &one, sizeof(uint32_t));
                obj.instanceData.w = 0;

                if (obj.shaderGroupIndex == SHADER_GROUP_TRANSPARENT)
                    transparentObjectCount++;

                recordSelectedSlot(meshRender.entity, currentObjectCount); // VK-1490
                currentObjectCount++;
            }
        }

    }

    void MergedMeshBuffer::updateObjects(const std::vector<mesh::MeshRenderData>& renderData,
                                         const ObjectResolvers& resolvers)
    {
        currentObjectCount = 0;
        transparentObjectCount = 0;
        currentInstanceCount = 0;
        selectedObjectSlots.clear(); // VK-1490: slots re-resolve with the rebuilt object list
        objectLimitHit = false;
        instanceLimitHit = false;

        // The parallel path is used only for large scenes with many unique (non-instanced) objects.
        if (renderData.size() < PARALLEL_OBJECT_THRESHOLD)
            updateObjectsSequential(renderData, resolvers);
        else
            updateObjectsLargeScene(renderData, resolvers);

        warnWhenFull();
    }

    void MergedMeshBuffer::warnWhenFull()
    {
        const bool full = objectLimitHit || instanceLimitHit;
        if (full && !limitWarned)
        {
            vfLogWarning("MergedMeshBuffer: the scene has more than {} {}, so part of it is not drawn",
                         objectLimitHit ? maxObjectCount : maxInstanceCount, objectLimitHit ? "objects" : "instances");
        }
        limitWarned = full;
    }

    void MergedMeshBuffer::updateObjectsLargeScene(const std::vector<mesh::MeshRenderData>& renderData,
                                                   const ObjectResolvers& resolvers)
    {
        // ── Phase 1: Sequential pre-pass ──
        // Pre-populate mutable caches, build work items, handle instanced groups.
        // Instanced groups are processed here (sequential) because they write to
        // the shared instance transform buffer with offsets.
        parallelWorkItems.clear();

        for (const auto& meshRender : renderData)
        {
            auto meshIt = meshPathToIndex.find(meshRender.meshPath);
            if (meshIt == meshPathToIndex.end()) continue;

            const auto& meshInfo = registeredMeshes[meshIt->second];

            const auto& insts = meshRender.effectiveInstanceTransforms(); // #9: cache view or owned
            if (!insts.empty())
            {
                uint32_t instanceCount = static_cast<uint32_t>(insts.size());

                for (uint32_t subIdx = 0; subIdx < meshInfo.submeshCount; ++subIdx)
                {
                    if (meshRender.submeshIndex >= 0 &&
                        subIdx != static_cast<uint32_t>(meshRender.submeshIndex))
                        continue;

                    const auto& submeshLoc = allSubmeshLocations[meshInfo.firstSubmeshIndex + subIdx];
                    if (!submeshLoc.hasRenderableLOD()) continue;
                    // The work items gathered so far get their slots after the instanced ones.
                    if (parallelWorkItems.size() + currentObjectCount >= maxObjectCount)
                    {
                        objectLimitHit = true;
                        break;
                    }
                    if (currentInstanceCount + instanceCount > maxInstanceCount)
                    {
                        instanceLimitHit = true;
                        break;
                    }

                    GPUObjectData& obj = cpuObjectData[currentObjectCount];
                    populateObjectData(obj, meshRender, submeshLoc, resolvers);
                    obj.entityId = currentObjectCount;

                    obj.modelMatrix = insts[0].modelMatrix;

                    std::memcpy(&obj.aabbMax.w, &instanceCount, sizeof(uint32_t));
                    obj.instanceData.w = currentInstanceCount;
                    writeStartFade(obj, meshRender);
                    obj.flags |= ObjectFlags::Instanced;

                    for (uint32_t i = 0; i < instanceCount; ++i)
                    {
                        auto& inst = cpuInstanceTransforms[currentInstanceCount + i];
                        inst.modelMatrix = insts[i].modelMatrix;
                        inst.albedoOverride = insts[i].albedo;
                        inst.pbrOverride = insts[i].pbrParams;
                        inst.iblOverride = insts[i].iblParams;
                    }
                    currentInstanceCount += instanceCount;

                    if (obj.shaderGroupIndex == SHADER_GROUP_TRANSPARENT)
                        transparentObjectCount++;
                    recordSelectedSlot(meshRender.entity, currentObjectCount); // VK-1490
                    currentObjectCount++;
                }
            }
            else
            {
                for (uint32_t subIdx = 0; subIdx < meshInfo.submeshCount; ++subIdx)
                {
                    if (meshRender.submeshIndex >= 0 &&
                        subIdx != static_cast<uint32_t>(meshRender.submeshIndex))
                        continue;

                    const auto& submeshLoc = allSubmeshLocations[meshInfo.firstSubmeshIndex + subIdx];
                    if (!submeshLoc.hasRenderableLOD()) continue;
                    if (parallelWorkItems.size() + currentObjectCount >= maxObjectCount)
                    {
                        objectLimitHit = true;
                        break;
                    }

                    const auto* subMat = meshRender.getMaterialForSubmesh(submeshLoc.submeshName);
                    std::string materialPath;
                    if (subMat)
                    {
                        materialPath = subMat->materialPath;
                    }
                    else
                    {
                        materialPath = meshRender.defaultMaterialPath;
                        if (!materialPath.empty() && pbrCache.find(materialPath) == pbrCache.end())
                        {
                            pbrCache.emplace(materialPath,
                                mesh::MaterialPBRExtractor::extractPBRFromPath(materialPath));
                        }
                    }

                    if (!materialPath.empty() && resolvers.time > 0.0f &&
                        material::isInstanceFile(materialPath))
                    {
                        if (instanceToParentCache.find(materialPath) == instanceToParentCache.end())
                        {
                            auto instanceData = resource::ResourceManager::loadMaterialInstance(asset::AssetRef::fromPath(materialPath));
                            if (instanceData && instanceData->parentMaterialRef.isValid())
                            {
                                std::string parentPath = instanceData->parentMaterialRef.resolve();
                                instanceToParentCache[materialPath] = parentPath;

                                // Cache resolved named-parameter overrides for the parallel
                                // emission evaluation (applyDynamicEmission)
                                auto parentMaterial = resource::ResourceManager::loadMaterial(
                                    instanceData->parentMaterialRef);
                                if (parentMaterial)
                                {
                                    material::MaterialParameterSet parentSet =
                                        material::collectParameters(parentMaterial->graph);
                                    instanceOverrideCache[materialPath] =
                                        material::resolveOverrides(parentSet, instanceData.get());
                                }
                            }
                        }
                    }

                    parallelWorkItems.push_back({&meshRender, &submeshLoc});
                }
            }
        }

        uint32_t nonInstancedStart = currentObjectCount;
        uint32_t totalWork = static_cast<uint32_t>(parallelWorkItems.size());

        // VK-1490: work item i lands at object slot nonInstancedStart + i, so the
        // selection slots can be recorded up front (no need to touch the parallel
        // populate loop).
        if (!selectedEntities.empty())
        {
            for (uint32_t i = 0; i < totalWork; ++i)
            {
                recordSelectedSlot(parallelWorkItems[i].meshRender->entity, nonInstancedStart + i);
            }
        }

        if (totalWork > 0)
        {
            std::atomic<uint32_t> transparentCount{0};

            threading::JobSystem::instance().parallelFor(totalWork,
                [&](uint32_t begin, uint32_t end)
                {
                    for (uint32_t i = begin; i < end; ++i)
                    {
                        const auto& work = parallelWorkItems[i];
                        uint32_t objIdx = nonInstancedStart + i;
                        GPUObjectData& obj = cpuObjectData[objIdx];

                        populateObjectData(obj, *work.meshRender, *work.submeshLoc, resolvers);
                        obj.entityId = objIdx;

                        uint32_t one = 1;
                        std::memcpy(&obj.aabbMax.w, &one, sizeof(uint32_t));
                        obj.instanceData.w = 0;

                        if (obj.shaderGroupIndex == SHADER_GROUP_TRANSPARENT)
                        {
                            transparentCount.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }, 256);

            currentObjectCount += totalWork;
            transparentObjectCount += transparentCount.load(std::memory_order_relaxed);
        }

    }

}
