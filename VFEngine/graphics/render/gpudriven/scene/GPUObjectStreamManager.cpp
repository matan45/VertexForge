#include "GPUObjectStreamManager.hpp"
#include "MergedMeshBuffer.hpp"
#include "../../mesh/MeshTypes.hpp"
#include "components/CoreComponents.hpp"
#include "scene/EntityRegistry.hpp"
#include "print/Log.hpp"
#include <material/TerrainBlendCurve.hpp> // VK-1620: packTerrainBlendParams
#include <algorithm>
#include <cstring>
#include <utility>

namespace render::gpudriven
{
    GPUObjectStreamManager::GPUObjectStreamManager(MergedMeshBuffer& buffer)
        : buffer(buffer)
    {
    }

    void GPUObjectStreamManager::init(const ObjectStreamConfig& cfg)
    {
        config = cfg;
        entries.clear();
        sectorObjects.clear();
        currentFrame = 0;
        stats = {};

        vfLogInfo("GPUObjectStreamManager: Initialized (uploads/frame={}, evictions/frame={}, "
                  "eviction threshold={:.0f}%, target={:.0f}%)",
                  config.maxUploadsPerFrame, config.maxEvictionsPerFrame,
                  config.evictionThreshold * 100.0f, config.evictionTarget * 100.0f);
    }

    void GPUObjectStreamManager::cleanup()
    {
        // Free all active GPU slots
        for (const auto& [uuid, entry] : entries)
        {
            buffer.freeEntitySlots(uuid);
        }
        entries.clear();
        sectorObjects.clear();
        stats = {};
    }

    void GPUObjectStreamManager::registerSectorObjects(
        uint64_t sectorId,
        const std::vector<std::pair<uint64_t, entt::entity>>& entities,
        entt::registry& registry)
    {
        // This pool is per-entity and NON-instanced: processUploads() emits one GPUObjectData
        // per submesh (aabbMax.w = 1, instanceData INVALID), bounded by MAX_GPU_OBJECTS.
        // Packed foliage/vegetation deliberately bypass it — they carry no entity/MeshComponent
        // and render through the instanced MeshRenderData.instanceTransforms path
        // (MAX_GPU_INSTANCES). See VK-1579: foliage rides terrain-tile streaming, not this.
        auto& sectorSet = sectorObjects[sectorId];

        for (const auto& [uuid, entity] : entities)
        {
            if (entries.count(uuid)) continue;

            ObjectStreamEntry entry;
            entry.entityUUID = uuid;
            entry.entity = entity;
            entry.sectorId = sectorId;
            entry.state = ObjectStreamState::Queued;

            if (registry.valid(entity))
            {
                auto* transform = registry.try_get<components::WorldTransformComponent>(entity);
                if (transform)
                {
                    entry.position = glm::vec3(transform->worldMatrix[3]);
                }

                auto* transformComp = registry.try_get<components::TransformComponent>(entity);
                if (transformComp)
                {
                    entry.isStatic = transformComp->isStatic;
                }
            }

            entries[uuid] = entry;
            sectorSet.insert(uuid);
        }

        vfLogDebug("GPUObjectStreamManager: Registered {} objects for sector {}",
                  entities.size(), sectorId);
    }

    void GPUObjectStreamManager::unregisterSectorObjects(uint64_t sectorId)
    {
        auto it = sectorObjects.find(sectorId);
        if (it == sectorObjects.end()) return;

        uint32_t freedCount = 0;
        for (uint64_t uuid : it->second)
        {
            auto entryIt = entries.find(uuid);
            if (entryIt == entries.end()) continue;

            freedCount += buffer.freeEntitySlots(uuid);
            entries.erase(entryIt);
        }

        sectorObjects.erase(it);

        if (freedCount > 0)
        {
            buffer.rebuildActiveIndexList();
        }

        vfLogDebug("GPUObjectStreamManager: Unregistered sector {} ({} GPU slots freed)",
                  sectorId, freedCount);
    }

    void GPUObjectStreamManager::requeue(uint64_t uuid, ObjectStreamEntry& entry)
    {
        buffer.freeEntitySlots(uuid);
        entry.state = ObjectStreamState::Queued;
    }

    void GPUObjectStreamManager::requeueObjectsUsingMesh(const std::string& meshPath, entt::registry& registry)
    {
        bool requeued = false;
        for (auto& [uuid, entry] : entries)
        {
            if (entry.state != ObjectStreamState::Active || !registry.valid(entry.entity))
                continue;
            const auto* mesh = registry.try_get<components::MeshComponent>(entry.entity);
            if (!mesh || mesh->meshRef.resolve() != meshPath)
                continue;
            requeue(uuid, entry);
            requeued = true;
        }
        if (requeued)
            buffer.rebuildActiveIndexList();
    }

    void GPUObjectStreamManager::requeueActiveObjects()
    {
        // Mirror processEvictions per-entry: free the resident slot and drop back to Queued so the next
        // update() re-runs the resolver + re-uploads. Objects re-stream over the following frames at the
        // configured upload budget (a brief re-stream on a rare SVT toggle, not a scene reload).
        uint32_t requeued = 0;
        for (auto& [uuid, entry] : entries)
        {
            if (entry.state != ObjectStreamState::Active)
                continue;
            requeue(uuid, entry);
            ++requeued;
        }
        if (requeued > 0)
            buffer.rebuildActiveIndexList();
        vfLogDebug("GPUObjectStreamManager: requeued {} resident objects for texture re-resolve", requeued);
    }

    void GPUObjectStreamManager::update(
        const glm::vec3& cameraPosition,
        const ObjectResolvers& resolvers,
        entt::registry& registry)
    {
        currentFrame++;

        updatePriorities(cameraPosition);
        processEvictions();
        // VK-1896: a mesh streams its coarsest LOD first, so an object uploaded early keeps gaining LODs.
        buffer.refreshStreamedSlots();
        processUploads(resolvers, registry);

        buffer.rebuildActiveIndexList();
        updateStats();
    }

    void GPUObjectStreamManager::updatePriorities(const glm::vec3& cameraPosition)
    {
        for (auto& [uuid, entry] : entries)
        {
            entry.distanceToCamera = glm::length(entry.position - cameraPosition);
            entry.priority = calculatePriority(entry, cameraPosition);
        }
    }

    float GPUObjectStreamManager::calculatePriority(
        const ObjectStreamEntry& entry,
        const glm::vec3& cameraPos) const
    {
        float distancePriority = 1.0f / (1.0f + entry.distanceToCamera * 0.01f);
        float staticBonus = entry.isStatic ? 0.1f : 0.0f;
        float activeBonus = (entry.state == ObjectStreamState::Active) ? config.hysteresisMargin : 0.0f;

        return distancePriority + staticBonus + activeBonus;
    }

    void GPUObjectStreamManager::processEvictions()
    {
        uint32_t maxSlots = buffer.getMaxObjectCount();
        uint32_t usedSlots = buffer.getMappedSlotCount();
        float utilization = static_cast<float>(usedSlots) / static_cast<float>(maxSlots);

        if (utilization < config.evictionThreshold) return;

        // Gather active entries, sorted by priority (lowest first for eviction)
        std::vector<uint64_t> candidates;
        candidates.reserve(entries.size());
        for (const auto& [uuid, entry] : entries)
        {
            if (entry.state == ObjectStreamState::Active)
            {
                candidates.push_back(uuid);
            }
        }

        std::sort(candidates.begin(), candidates.end(),
            [this](uint64_t a, uint64_t b) {
                return entries.at(a).priority < entries.at(b).priority;
            });

        uint32_t evicted = 0;
        float targetUtilization = config.evictionTarget;
        uint32_t targetSlots = static_cast<uint32_t>(targetUtilization * maxSlots);

        for (uint64_t uuid : candidates)
        {
            if (usedSlots <= targetSlots || evicted >= config.maxEvictionsPerFrame)
                break;

            usedSlots -= buffer.freeEntitySlots(uuid);
            entries[uuid].state = ObjectStreamState::Queued;
            evicted++;
        }

        stats.evictionsThisFrame = evicted;
    }

    void GPUObjectStreamManager::processUploads(
        const ObjectResolvers& resolvers,
        entt::registry& registry)
    {
        // Gather queued entries, sorted by priority (highest first)
        std::vector<uint64_t> candidates;
        for (const auto& [uuid, entry] : entries)
        {
            if (entry.state == ObjectStreamState::Queued)
            {
                candidates.push_back(uuid);
            }
        }

        std::sort(candidates.begin(), candidates.end(),
            [this](uint64_t a, uint64_t b) {
                return entries.at(a).priority > entries.at(b).priority;
            });

        uint32_t uploaded = 0;

        for (uint64_t uuid : candidates)
        {
            if (uploaded >= config.maxUploadsPerFrame) break;

            auto& entry = entries[uuid];

            // Validate entity is still alive
            if (!registry.valid(entry.entity)) continue;

            // Check if entity has required components
            auto* meshComp = registry.try_get<components::MeshComponent>(entry.entity);
            auto* worldTransform = registry.try_get<components::WorldTransformComponent>(entry.entity);
            if (!meshComp || !worldTransform) continue;

            std::string meshPath = meshComp->meshRef.resolve();
            if (meshPath.empty()) continue;

            // The submeshes this entity draws. It waits until one of them has a renderable LOD.
            std::vector<uint32_t> submeshes;
            for (const auto& meshInfo : buffer.getRegisteredMeshes())
            {
                if (meshInfo.meshPath == meshPath)
                {
                    submeshes = streamedSubmeshes(meshInfo, meshComp->submeshIndex);
                    break;
                }
            }
            const auto& locations = buffer.getAllSubmeshLocations();
            const bool renderable = std::any_of(submeshes.begin(), submeshes.end(),
                [&locations](uint32_t submesh) { return locations[submesh].hasRenderableLOD(); });
            if (!renderable) continue;

            // Build MeshRenderData for this entity
            mesh::MeshRenderData renderData;
            renderData.entity = entry.entity;
            renderData.meshPath = meshPath;
            renderData.modelMatrix = worldTransform->worldMatrix;
            renderData.maxDrawDistance = meshComp->maxDrawDistance;
            renderData.submeshIndex = meshComp->submeshIndex;
            renderData.renderLayer = meshComp->renderLayer; // VK-1415
            renderData.showBoundingBox = false;

            auto* materialComp = registry.try_get<components::MaterialComponent>(entry.entity);
            if (materialComp)
            {
                renderData.defaultMaterialPath = materialComp->defaultMaterialRef.resolve();
                for (const auto& subMatPair : materialComp->subMeshMaterials)
                {
                    mesh::SubMeshMaterialInfo info;
                    info.materialPath = subMatPair.second.resolve();
                    renderData.submeshMaterials[subMatPair.first] = info;
                }
            }

            // VK-1897: a slot for every submesh up front, also for one that is still streaming: its LOD mask is 0,
            // so the culls skip it until refreshStreamedSlots() finds its first LOD.
            std::vector<StreamedSlot> slots;
            slots.reserve(submeshes.size());
            for (uint32_t submesh : submeshes)
            {
                const uint32_t slot = buffer.allocateObjectSlot();
                if (slot == FreeListAllocator::ALLOCATION_FAILED) break;
                slots.push_back({slot, submesh});
            }
            if (slots.size() != submeshes.size())
            {
                for (const StreamedSlot& streamed : slots)
                    buffer.freeObjectSlot(streamed.slot);
                break;
            }

            // Build GPUObjectData for each submesh
            for (const StreamedSlot& streamed : slots)
            {
                const SubmeshLocation& location = locations[streamed.submeshLocation];

                GPUObjectData obj{};
                obj.modelMatrix = renderData.modelMatrix;
                float drawDistSq = renderData.maxDrawDistance > 0.0f
                    ? renderData.maxDrawDistance * renderData.maxDrawDistance : 0.0f;
                obj.aabbMin.w = drawDistSq;
                writeSubmeshGeometry(obj, location);

                obj.lodThresholds = glm::vec4(LOD_THRESHOLD_0, LOD_THRESHOLD_1, LOD_THRESHOLD_2, 0.0f);

                // Material - resolve from submesh materials or default
                const auto* subMat = renderData.getMaterialForSubmesh(location.submeshName);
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
                    obj.albedo = glm::vec4(1.0f);
                    obj.materialParams = glm::vec4(0.0f, 0.5f, 1.0f, 0.0f);
                    obj.iblParams = glm::vec4(1.0f, 0.5f, 0.5f, 0.0f);
                    materialPath = renderData.defaultMaterialPath;
                }

                // Texture indices
                if (resolvers.textureResolver && !materialPath.empty())
                {
                    obj.textureIndices0 = glm::uvec4(
                        resolvers.textureResolver(materialPath, TextureSlotType::Albedo),
                        resolvers.textureResolver(materialPath, TextureSlotType::Normal),
                        resolvers.textureResolver(materialPath, TextureSlotType::ORM),
                        resolvers.textureResolver(materialPath, TextureSlotType::Metallic));
                    obj.textureIndices1 = glm::uvec4(
                        resolvers.textureResolver(materialPath, TextureSlotType::Roughness),
                        resolvers.textureResolver(materialPath, TextureSlotType::AO),
                        resolvers.textureResolver(materialPath, TextureSlotType::Emission),
                        resolvers.textureResolver(materialPath, TextureSlotType::Height));
                }
                else
                {
                    obj.textureIndices0 = glm::uvec4(INVALID_TEXTURE_INDEX);
                    obj.textureIndices1 = glm::uvec4(INVALID_TEXTURE_INDEX);
                }

                // Shader group
                obj.shaderGroupIndex = (resolvers.shaderGroupResolver && !materialPath.empty())
                    ? resolvers.shaderGroupResolver(materialPath) : 0;

                obj.entityId = streamed.slot;

                uint32_t one = 1;
                std::memcpy(&obj.aabbMax.w, &one, sizeof(uint32_t));
                obj.instanceData = glm::uvec4(INVALID_TEXTURE_INDEX, 0, 0, 0);

                if (entry.isStatic)
                    obj.flags |= ObjectFlags::ShadowStatic;

                // Uniform scale flag
                float scaleX = glm::length(glm::vec3(obj.modelMatrix[0]));
                float scaleY = glm::length(glm::vec3(obj.modelMatrix[1]));
                float scaleZ = glm::length(glm::vec3(obj.modelMatrix[2]));
                if (std::abs(scaleX - scaleY) < 0.001f && std::abs(scaleY - scaleZ) < 0.001f)
                {
                    obj.flags |= ObjectFlags::UniformScale;
                }

                // VK-1415: pack the render-layer index (0-31) into flags bits 18-22.
                obj.flags |= (renderData.renderLayer & ObjectFlags::LayerMask) << ObjectFlags::LayerShift;

                // VK-1493: pack toon shading model + profile index into flags bits 23-31.
                // Mirror the edit-mode fallback (MergedMeshBuffer::populateObjectData):
                // per-submesh material, else resolve from defaultMaterialPath so default-
                // material toon meshes shade the same in edit and play mode.
                {
                    uint8_t shadingModel = 0;
                    uint8_t toonProfileIndex = 0;
                    if (subMat)
                    {
                        shadingModel = subMat->shadingModel;
                        toonProfileIndex = subMat->toonProfileIndex;
                    }
                    else if (resolvers.shadingResolver && !materialPath.empty())
                    {
                        auto shading = resolvers.shadingResolver(materialPath);
                        shadingModel = shading.first;
                        toonProfileIndex = shading.second;
                    }
                    ObjectFlags::packShadingFlags(obj.flags, shadingModel, toonProfileIndex);
                }

                // VK-1620: mesh-into-terrain blending, packed HERE as well as in the edit-mode
                // path. That symmetry is the whole point — VK-1580's FoliageWind bit is set
                // only in MergedMeshBuffer::populateObjectData, so foliage wind silently does
                // nothing in play mode. Blending must not inherit that.
                //
                // VK-1648: which is why the defaultMaterialPath fallback is here too, exactly
                // as for toon above. Reading `subMat` alone made a blend authored on the mesh's
                // own material work in the viewport and silently stop the moment you pressed
                // Play — the prop's base popping out of the ground.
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
                    else if (resolvers.terrainBlendResolver && !materialPath.empty())
                    {
                        const auto blend = resolvers.terrainBlendResolver(materialPath);
                        blendToTerrain = blend.blendToTerrain;
                        band = blend.band;
                        contrast = blend.contrast;
                    }

                    if (blendToTerrain)
                    {
                        obj.flags |= ObjectFlags::BlendToTerrain;
                        obj.instanceData.z = material::packTerrainBlendParams(band, contrast);
                    }
                }

                buffer.updateObjectAtSlot(streamed.slot, obj);
            }

            buffer.assignEntitySlots(uuid, std::move(slots));
            entry.state = ObjectStreamState::Active;
            entry.lastAccessFrame = currentFrame;
            uploaded++;
        }

        stats.uploadsThisFrame = uploaded;
    }

    void GPUObjectStreamManager::updateStats()
    {
        uint32_t active = 0;
        uint32_t queued = 0;
        for (const auto& [uuid, entry] : entries)
        {
            if (entry.state == ObjectStreamState::Active) active++;
            else if (entry.state == ObjectStreamState::Queued) queued++;
        }

        stats.totalRegistered = static_cast<uint32_t>(entries.size());
        stats.activeOnGPU = active;
        stats.queuedForUpload = queued;
        stats.slotUtilization = buffer.getMaxObjectCount() > 0
            ? static_cast<float>(buffer.getMappedSlotCount()) / static_cast<float>(buffer.getMaxObjectCount()) : 0.0f;
    }
}
