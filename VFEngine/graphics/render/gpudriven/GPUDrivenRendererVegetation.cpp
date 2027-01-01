#include "GPUDrivenRenderer.hpp"
#include "print/Log.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/VegetationComponents.hpp"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>
#include "../vegetation/GrassMeshShaderPipeline.hpp"
#include "../vegetation/WindSystem.hpp"
#include "../vegetation/VegetationGPUTypes.hpp"
#include "../vegetation/VegetationBufferManager.hpp"
#include "../vegetation/GrassStreamManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "terrain/TerrainTile.hpp"
#include "vegetation/VegetationTypes.hpp"
#include "vegetation/WindConfig.hpp"
#include "scene/BindlessTextureManager.hpp"
#include "scene/TextureResidencyPlan.hpp"

// Windows defines MemoryBarrier as a macro - undefine it to use vk::MemoryBarrier
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

namespace render::gpudriven
{
    uint64_t GPUDrivenRenderer::makeTileKey(int32_t x, int32_t z)
    {
        return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) |
               static_cast<uint64_t>(static_cast<uint32_t>(z));
    }

    void GPUDrivenRenderer::setBillboardPaletteFromEntries(const std::vector<::vegetation::BillboardPaletteEntry>& entries)
    {
        vegetation.billboardPalette.clear();
        for (const auto& e : entries)
        {
            detail::VegetationState::BillboardGPUEntry gpu;
            gpu.mode = static_cast<uint32_t>(e.mode);
            gpu.weight = e.weight;
            gpu.scaleMin = e.scaleRange.x;
            gpu.scaleMax = e.scaleRange.y;
            gpu.visible = e.visible;
            gpu.texturePath = e.texturePath;
            vegetation.billboardPalette.push_back(std::move(gpu));
        }
    }

    bool GPUDrivenRenderer::refreshBillboardPalette(const std::vector<terrain::TerrainTile*>& visibleTiles)
    {
        constexpr float notDrawn = std::numeric_limits<float>::max();
        const glm::vec2 camera(cachedCamera.position.x, cachedCamera.position.z);
        float distance = notDrawn;
        for (const auto* tile : visibleTiles)
        {
            if (!tile || tile->billboardInstances.empty()) continue;
            const float size = tile->config.worldTileSize;
            const glm::vec2 corner = glm::vec2(tile->coord.x, tile->coord.z) * size;
            distance = std::min(distance, distanceToSquare(camera, corner, size));
            for (const TextureView& view : otherViews)
            {
                const glm::vec2 position(view.position.x, view.position.z);
                distance = std::min(distance, detailDistance(view, distanceToSquare(position, corner, size)));
            }
        }

        bool slotsChanged = false;
        for (auto& entry : vegetation.billboardPalette)
        {
            if (entry.texturePath.empty()) continue;

            const core::TextureKey key(entry.texturePath, true);
            const uint32_t slot = resolveTextureSlot(key);
            slotsChanged |= slot != entry.bindlessIndex;
            entry.bindlessIndex = slot;
            if (textureStreamManager && entry.visible && distance != notDrawn)
                textureStreamManager->reportUse(key, distance);
        }
        return slotsChanged;
    }

    void GPUDrivenRenderer::createGrassBuffers(uint32_t maxInstances)
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DeviceSize instanceSize = maxInstances * sizeof(vegetation::GrassInstanceGPU);

        core::BufferInfoRequest instanceRequest(vkDevice, device.getPhysicalDevice());
        instanceRequest.size = instanceSize;
        instanceRequest.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
        instanceRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::BufferUtilities::createBuffer(instanceRequest,
                                            vegetation.grassInstanceBuffer,
                                            vegetation.grassInstanceBufferAllocation, device.getMemoryManager());

        // Counter buffer (device-local, reset via vkCmdFillBuffer on GPU timeline)
        core::BufferInfoRequest counterRequest(vkDevice, device.getPhysicalDevice());
        counterRequest.size = sizeof(uint32_t);
        counterRequest.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
        counterRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::BufferUtilities::createBuffer(counterRequest,
                                            vegetation.grassCounterBuffer,
                                            vegetation.grassCounterBufferAllocation, device.getMemoryManager());

        vegetation.grassInstanceCapacity = maxInstances;
    }

    void GPUDrivenRenderer::initVegetationSubsystems(vk::DescriptorSetLayout iblDescriptorSetLayout,
                                                      const std::vector<vk::Format>& colorFormats, vk::Format depthFormat)
    {
        vegetation.windSystem = std::make_unique<vegetation::WindSystem>();
        vegetation.windSystem->init(device);

        vegetation.bufferManager = std::make_unique<vegetation::VegetationBufferManager>();
        vegetation.bufferManager->init(device);

        vegetation.grassStreamManager = std::make_unique<vegetation::GrassStreamManager>();
        vegetation.grassStreamManager->init(device, *vegetation.bufferManager);

        // Grass instance buffers - start with moderate capacity, grows on demand
        constexpr uint32_t initialGrassCapacity = 512 * 1024; // ~512K instances (~24MB)
        createGrassBuffers(initialGrassCapacity);

        vegetation.grassMeshPipeline = std::make_unique<vegetation::GrassMeshShaderPipeline>();
        vk::DescriptorSetLayout lightLayout = lightBufferManager
            ? lightBufferManager->getDescriptorSetLayout()
            : vk::DescriptorSetLayout{};
        vk::DescriptorSetLayout bindlessLayout = bindlessTextures
            ? bindlessTextures->getDescriptorSetLayout()
            : vk::DescriptorSetLayout{};
        vegetation.grassMeshPipeline->init(
            device,
            cameraBuffer->getDescriptorSetLayout(),
            vegetation.windSystem->getDescriptorSetLayout(),
            lightLayout,
            bindlessLayout,
            colorFormats, depthFormat
        );

        vegetation.grassInitialized = true;
        vegetation.cachedColorFormats = colorFormats;
        vegetation.cachedDepthFormat = depthFormat;

        vfLogInfo("GPUDrivenRenderer: Vegetation subsystems initialized");
    }

    void GPUDrivenRenderer::updateWind(const ::vegetation::WindConfig& config)
    {
        if (vegetation.windSystem)
        {
            vegetation.windSystem->update(shaderTime, config);
        }
    }

    void GPUDrivenRenderer::updateVegetationStreaming(const std::vector<terrain::TerrainTile*>& visibleTiles,
                                                       const std::vector<terrain::TerrainTile*>& allLoadedTiles,
                                                       const glm::vec3& cameraPosition)
    {
        if (!initialized || !vegetation.grassInitialized) return;

        // Cache ALL loaded tiles for grass compute dispatch later in the frame
        // Using allLoadedTiles instead of visibleTiles prevents grass from disappearing
        // when tiles leave the camera frustum or stream out and back in
        vegetation.cachedVisibleTiles.assign(allLoadedTiles.begin(), allLoadedTiles.end());

        // Sync tile size from actual terrain config (may differ from default 32)
        if (!allLoadedTiles.empty() && allLoadedTiles[0])
        {
            float actualTileSize = allLoadedTiles[0]->config.worldTileSize;
            if (vegetation.grassStreamManager)
            {
                auto cfg = vegetation.grassStreamManager->getConfig();
                cfg.worldTileSize = actualTileSize;
                vegetation.grassStreamManager->setConfig(cfg);
            }
        }

        // Sync vegetation tiles with all loaded terrain tiles.
        // Auto-register tiles that appear and auto-remove tiles that stream out.
        std::unordered_set<uint64_t> currentlyLoaded;

        for (const auto* tile : allLoadedTiles)
        {
            if (!tile) continue;

            int32_t cx = tile->coord.x;
            int32_t cz = tile->coord.z;
            uint64_t key = makeTileKey(cx, cz);
            currentlyLoaded.insert(key);

            if (!vegetation.registeredTileKeys.contains(key))
            {
                vegetation.registeredTileKeys.insert(key);

                if (vegetation.grassStreamManager)
                {
                    vegetation.grassStreamManager->addTile(cx, cz);
                }
            }
        }

        // Remove tiles that are no longer loaded (streamed out)
        auto it = vegetation.registeredTileKeys.begin();
        while (it != vegetation.registeredTileKeys.end())
        {
            if (!currentlyLoaded.contains(*it))
            {
                uint64_t key = *it;
                int32_t cx = static_cast<int32_t>(key >> 32);
                int32_t cz = static_cast<int32_t>(key & 0xFFFFFFFF);

                if (vegetation.grassStreamManager)
                {
                    vegetation.grassStreamManager->removeTile(cx, cz);
                }

                it = vegetation.registeredTileKeys.erase(it);
            }
            else
            {
                ++it;
            }
        }

        if (vegetation.grassStreamManager)
        {
            vegetation.grassStreamManager->update(cameraPosition);
        }
    }

    void GPUDrivenRenderer::addVegetationTile(int32_t coordX, int32_t coordZ)
    {
        uint64_t key = makeTileKey(coordX, coordZ);
        vegetation.registeredTileKeys.insert(key);

        if (vegetation.grassStreamManager)
        {
            vegetation.grassStreamManager->addTile(coordX, coordZ);
        }
    }

    void GPUDrivenRenderer::removeVegetationTile(int32_t coordX, int32_t coordZ)
    {
        uint64_t key = makeTileKey(coordX, coordZ);
        vegetation.registeredTileKeys.erase(key);

        if (vegetation.grassStreamManager)
        {
            vegetation.grassStreamManager->removeTile(coordX, coordZ);
        }
    }

    void GPUDrivenRenderer::clearVegetationData()
    {
        for (uint64_t key : vegetation.registeredTileKeys)
        {
            int32_t coordX = static_cast<int32_t>(key >> 32);
            int32_t coordZ = static_cast<int32_t>(key & 0xFFFFFFFF);

            if (vegetation.grassStreamManager)
            {
                vegetation.grassStreamManager->removeTile(coordX, coordZ);
            }
        }
        vegetation.registeredTileKeys.clear();

        // Clear cached tile pointers to prevent dangling pointer access
        // in dispatchGrassCompute on the next frame
        vegetation.cachedVisibleTiles.clear();
        vegetation.currentGrassInstanceCount = 0;
    }

    void GPUDrivenRenderer::markVegetationTileDirty(int32_t coordX, int32_t coordZ)
    {
        if (vegetation.grassStreamManager)
        {
            vegetation.grassStreamManager->markTileDirty(coordX, coordZ);
        }
    }

    void GPUDrivenRenderer::autoLoadBillboardPaletteFromECS()
    {
        if (!vegetation.billboardPalette.empty()) return;
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::GrassComponent>();
        for (auto entity : view)
        {
            const auto& palette = view.get<components::GrassComponent>(entity).billboardPalette;
            if (!palette.empty())
                setBillboardPaletteFromEntries(palette);
            break;
        }
    }

    bool GPUDrivenRenderer::needsVegetationUpload(const std::vector<terrain::TerrainTile*>& tiles) const
    {
        for (const auto* tile : tiles)
        {
            if (tile && tile->billboardInstancesGPUDirty)
                return true;
        }
        if (vegetation.currentGrassInstanceCount == 0)
        {
            for (const auto* tile : tiles)
            {
                if (tile && !tile->billboardInstances.empty())
                    return true;
            }
        }
        return false;
    }

    std::vector<vegetation::GrassInstanceGPU> GPUDrivenRenderer::collectBillboardInstances(
        const std::vector<terrain::TerrainTile*>& tiles)
    {
        std::vector<vegetation::GrassInstanceGPU> result;
        float maxVegDist = vegetation.grassConfig.fadeEndDistance;

        for (auto* tile : tiles)
        {
            if (!tile || tile->billboardInstances.empty()) continue;

            float tileCenterX = static_cast<float>(tile->coord.x) * tile->config.worldTileSize
                              + tile->config.worldTileSize * 0.5f;
            float tileCenterZ = static_cast<float>(tile->coord.z) * tile->config.worldTileSize
                              + tile->config.worldTileSize * 0.5f;
            float tdx = cachedCamera.position.x - tileCenterX;
            float tdz = cachedCamera.position.z - tileCenterZ;
            float cullDist = maxVegDist + tile->config.worldTileSize;
            if (tdx * tdx + tdz * tdz > cullDist * cullDist) continue;

            for (const auto& inst : tile->billboardInstances)
            {
                if (result.size() >= vegetation.grassInstanceCapacity) break;

                uint32_t texIdx = 0xFFFFFFFF;
                uint32_t bbMode = 0;
                if (inst.paletteEntryIndex < static_cast<uint32_t>(vegetation.billboardPalette.size()))
                {
                    const auto& entry = vegetation.billboardPalette[inst.paletteEntryIndex];
                    if (!entry.visible) continue;
                    texIdx = entry.bindlessIndex;
                    bbMode = entry.mode;
                }

                vegetation::GrassInstanceGPU gpu;
                gpu.positionAndRotation = glm::vec4(inst.position, inst.rotation);
                gpu.scaleAndDensity = glm::vec4(inst.scale * inst.heightScale,
                                                inst.scale * 0.5f, 1.0f, inst.windPhase);
                gpu.color = glm::vec4(
                    glm::uintBitsToFloat(texIdx),
                    glm::uintBitsToFloat(bbMode),
                    inst.tint, 0.0f);
                gpu.normalAndPad = glm::vec4(inst.normal, 0.0f);
                result.push_back(gpu);
            }

            tile->billboardInstancesGPUDirty = false;
        }
        return result;
    }

    void GPUDrivenRenderer::ensureInstanceStagingCapacity(detail::VegetationState::InstanceStaging& staging,
                                                          vk::DeviceSize requiredSize)
    {
        if (requiredSize <= staging.capacity) return;

        // The frame that used this slot last is finished: nothing reads the old buffer.
        vk::Device vkDevice = device.getLogicalDevice();
        core::BufferUtilities::destroyBuffer(vkDevice, staging.buffer, staging.allocation, device.getMemoryManager());

        vk::DeviceSize allocSize = requiredSize * 2;
        core::BufferInfoRequest request(vkDevice, device.getPhysicalDevice());
        request.size = allocSize;
        request.usage = vk::BufferUsageFlagBits::eTransferSrc;
        request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        core::BufferUtilities::createBuffer(request, staging.buffer, staging.allocation, device.getMemoryManager());
        staging.capacity = allocSize;
    }

    void GPUDrivenRenderer::dispatchGrassCompute(vk::CommandBuffer cmd,
                                                 const std::vector<terrain::TerrainTile*>& visibleTiles)
    {
        if (!initialized || !vegetation.grassInitialized) return;
        if (!vegetation.grassRenderingEnabled) return;

        // VK-1905: the instances are shared, and only the main view uploads them. A render texture or a probe face comes
        // earlier in the frame, any number of times, and draws what the last frame uploaded.
        if (GPUDrivenRenderer::isThreadLocalRTTContext()) return;

        const bool slotsChanged = refreshBillboardPalette(visibleTiles);
        if (!slotsChanged && !needsVegetationUpload(visibleTiles) && vegetation.currentGrassInstanceCount > 0)
            return;

        auto allInstances = collectBillboardInstances(visibleTiles);
        uint32_t instanceCount = static_cast<uint32_t>(allInstances.size());
        vegetation.currentGrassInstanceCount = instanceCount;
        if (instanceCount == 0) return;

        vk::DeviceSize dataSize = instanceCount * sizeof(vegetation::GrassInstanceGPU);

        if (instanceCount > vegetation.grassInstanceCapacity)
        {
            instanceCount = vegetation.grassInstanceCapacity;
            vegetation.currentGrassInstanceCount = instanceCount;
            dataSize = instanceCount * sizeof(vegetation::GrassInstanceGPU);
        }

        // One upload per frame at most, so the frame that used this slot last is finished.
        auto& staging = vegetation.instanceStaging[vegetation.instanceStagingSlot];
        vegetation.instanceStagingSlot = (vegetation.instanceStagingSlot + 1) % core::MAX_FRAMES_IN_FLIGHT;
        ensureInstanceStagingCapacity(staging, dataSize);

        std::memcpy(staging.allocation.mappedPtr, allInstances.data(), dataSize);

        const vk::PipelineStageFlags readers = core::sharedStages(device.getQueueFamilyIndices(),
            vk::PipelineStageFlagBits::eTaskShaderEXT | vk::PipelineStageFlagBits::eMeshShaderEXT);

        // The previous frame's draws may still read the instances.
        cmd.pipelineBarrier(readers, vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, {});
        cmd.copyBuffer(staging.buffer, vegetation.grassInstanceBuffer, vk::BufferCopy(0, 0, dataSize));
        cmd.updateBuffer(vegetation.grassCounterBuffer, 0, sizeof(uint32_t), &instanceCount);

        vk::MemoryBarrier barrier(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, readers, {}, 1, &barrier, 0, nullptr, 0, nullptr);

        if (vegetation.grassMeshPipeline)
        {
            vegetation.grassMeshPipeline->updateGrassDataDescriptors(
                vegetation.grassInstanceBuffer, vegetation.grassCounterBuffer);
        }
    }

    void GPUDrivenRenderer::renderGrassDraw(vk::CommandBuffer cmd,
                                             uint32_t screenWidth, uint32_t screenHeight)
    {
        if (!initialized || !vegetation.grassRenderingEnabled || !vegetation.grassInitialized)
        {
            return;
        }

        if (!vegetation.grassMeshPipeline || !vegetation.grassMeshPipeline->isInitialized())
        {
            return;
        }

        if (vegetation.currentGrassInstanceCount == 0)
        {
            return;
        }

        vegetation.grassMeshPipeline->updateSharedDescriptors(
            vegetation.windSystem ? vegetation.windSystem->getDescriptorSet() : vk::DescriptorSet{},
            lightBufferManager ? lightBufferManager->getDescriptorSet() : vk::DescriptorSet{},
            bindlessTextures ? bindlessTextures->getDescriptorSet() : vk::DescriptorSet{}
        );

        vegetation::GrassDispatchParams params;
        params.instanceCount = vegetation.currentGrassInstanceCount;
        params.fadeStartDistance = vegetation.grassConfig.fadeStartDistance;
        params.fadeEndDistance = vegetation.grassConfig.fadeEndDistance;
        params.baseColor = vegetation.grassConfig.baseColor;
        params.tipColor = vegetation.grassConfig.tipColor;
        params.sssDistortion = vegetation.grassConfig.sssDistortion;
        params.sssPower = vegetation.grassConfig.sssPower;
        params.sssScale = vegetation.grassConfig.sssScale;
        const vk::DescriptorSet renderTextureCamera = getThreadLocalCameraDescriptorSet();
        vegetation.grassMeshPipeline->dispatch(
            cmd, renderTextureCamera ? renderTextureCamera : cameraBuffer->getDescriptorSet(), params);
    }

    void GPUDrivenRenderer::cleanupVegetation()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        if (vegetation.grassMeshPipeline)
        {
            vegetation.grassMeshPipeline->cleanup();
            vegetation.grassMeshPipeline.reset();
        }

        if (vegetation.windSystem)
        {
            vegetation.windSystem->cleanup();
            vegetation.windSystem.reset();
        }

        if (vegetation.grassStreamManager)
        {
            vegetation.grassStreamManager->cleanup();
            vegetation.grassStreamManager.reset();
        }

        if (vegetation.bufferManager)
        {
            vegetation.bufferManager->cleanup();
            vegetation.bufferManager.reset();
        }

        core::BufferUtilities::destroyBuffer(vkDevice,
                                             vegetation.grassInstanceBuffer,
                                             vegetation.grassInstanceBufferAllocation, device.getMemoryManager());
        core::BufferUtilities::destroyBuffer(vkDevice,
                                             vegetation.grassCounterBuffer,
                                             vegetation.grassCounterBufferAllocation, device.getMemoryManager());

        for (auto& staging : vegetation.instanceStaging)
        {
            core::BufferUtilities::destroyBuffer(vkDevice, staging.buffer, staging.allocation, device.getMemoryManager());
            staging.capacity = 0;
        }

        vegetation.registeredTileKeys.clear();
        vegetation.grassInitialized = false;
    }
}
