#include "FogVolumeBufferManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../common/UniformBufferUpdate.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/Entity.hpp"
#include "components/Components.hpp"
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <limits>

namespace render::volumetric
{
    FogVolumeBufferManager::FogVolumeBufferManager(core::Device& device)
        : device(device)
    {
    }

    FogVolumeBufferManager::~FogVolumeBufferManager()
    {
        if (initialized)
        {
            cleanup();
        }
    }

    void FogVolumeBufferManager::init()
    {
        if (initialized) return;

        createBuffer();
        createDescriptorSetLayout();
        createDescriptorPool();
        allocateDescriptorSet();
        updateDescriptors();

        initialized = true;
    }

    void FogVolumeBufferManager::cleanup()
    {
        if (!initialized) return;

        const auto& dev = device.getLogicalDevice();

        if (descriptorPool)
        {
            dev.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }
        if (descriptorSetLayout)
        {
            dev.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        destroyBuffer();
        initialized = false;
    }

    void FogVolumeBufferManager::createBuffer()
    {
        const auto& dev = device.getLogicalDevice();
        const auto& physDev = device.getPhysicalDevice();

        core::BufferInfoRequest request(dev, physDev);
        request.size = sizeof(FogVolumeBlock);
        request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
        request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
        core::BufferUtilities::createBuffer(request, fogVolumeBuffer, fogVolumeAllocation, device.getMemoryManager());

        // The count is a loop bound in the shader, so it must never be garbage.
        block = {};
        core::BufferUtilities::copyToBuffer(dev, physDev, device.getGraphicsQueue(), device.getStagingCommandPool(),
                                            fogVolumeBuffer, &block, sizeof(block));
    }

    void FogVolumeBufferManager::destroyBuffer()
    {
        const auto& dev = device.getLogicalDevice();

        core::BufferUtilities::destroyBuffer(dev, fogVolumeBuffer, fogVolumeAllocation, device.getMemoryManager());
    }

    void FogVolumeBufferManager::createDescriptorSetLayout()
    {
        const auto& dev = device.getLogicalDevice();

        vk::DescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = vk::DescriptorType::eStorageBuffer;
        binding.descriptorCount = 1;
        binding.stageFlags = vk::ShaderStageFlagBits::eCompute;

        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;

        descriptorSetLayout = dev.createDescriptorSetLayout(layoutInfo);
    }

    void FogVolumeBufferManager::createDescriptorPool()
    {
        const auto& dev = device.getLogicalDevice();

        vk::DescriptorPoolSize poolSize{vk::DescriptorType::eStorageBuffer, 1};

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;

        descriptorPool = dev.createDescriptorPool(poolInfo);
    }

    void FogVolumeBufferManager::allocateDescriptorSet()
    {
        const auto& dev = device.getLogicalDevice();

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        descriptorSet = dev.allocateDescriptorSets(allocInfo)[0];
    }

    void FogVolumeBufferManager::updateDescriptors()
    {
        const auto& dev = device.getLogicalDevice();

        vk::DescriptorBufferInfo bufInfo{fogVolumeBuffer, 0, sizeof(FogVolumeBlock)};

        vk::WriteDescriptorSet write{};
        write.dstSet = descriptorSet;
        write.dstBinding = 0;
        write.dstArrayElement = 0;
        write.descriptorCount = 1;
        write.descriptorType = vk::DescriptorType::eStorageBuffer;
        write.pBufferInfo = &bufInfo;

        dev.updateDescriptorSets(1, &write, 0, nullptr);
    }

    void FogVolumeBufferManager::updateFromScene()
    {
        uint32_t& volumeCount = block.count.x;
        volumeCount = 0;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::FogVolumeComponent, components::WorldTransformComponent>();

        for (auto entity : view)
        {
            if (volumeCount >= MAX_FOG_VOLUMES) break;
            if (!scene::Entity::isEffectivelyActive(registry, entity)) continue;

            const auto& fog = view.get<components::FogVolumeComponent>(entity);
            const auto& world = view.get<components::WorldTransformComponent>(entity);

            GPUFogVolume gpuVol;

            // Compute world-to-local matrix that maps world position to [-1,1] unit volume
            // worldToLocal = Scale(1/halfExtents) * inverse(worldMatrix)
            glm::mat4 invWorld = glm::inverse(world.worldMatrix);
            glm::mat4 scaleToUnit = glm::scale(glm::mat4(1.0f),
                glm::vec3(1.0f / fog.halfExtents.x, 1.0f / fog.halfExtents.y, 1.0f / fog.halfExtents.z));
            gpuVol.worldToLocal = scaleToUnit * invWorld;

            // Compute world-space AABB from OBB
            glm::vec3 halfExt = fog.halfExtents;
            glm::vec3 corners[8] = {
                {-halfExt.x, -halfExt.y, -halfExt.z},
                { halfExt.x, -halfExt.y, -halfExt.z},
                {-halfExt.x,  halfExt.y, -halfExt.z},
                { halfExt.x,  halfExt.y, -halfExt.z},
                {-halfExt.x, -halfExt.y,  halfExt.z},
                { halfExt.x, -halfExt.y,  halfExt.z},
                {-halfExt.x,  halfExt.y,  halfExt.z},
                { halfExt.x,  halfExt.y,  halfExt.z}
            };

            glm::vec3 aabbMin(std::numeric_limits<float>::max());
            glm::vec3 aabbMax(std::numeric_limits<float>::lowest());

            for (const auto& corner : corners)
            {
                glm::vec3 worldCorner = glm::vec3(world.worldMatrix * glm::vec4(corner, 1.0f));
                aabbMin = glm::min(aabbMin, worldCorner);
                aabbMax = glm::max(aabbMax, worldCorner);
            }

            gpuVol.boundsMin = glm::vec4(aabbMin, 0.0f);
            gpuVol.boundsMax = glm::vec4(aabbMax, 0.0f);

            gpuVol.albedoAndDensity = glm::vec4(fog.albedo, fog.density);
            gpuVol.emissionAndFalloff = glm::vec4(fog.emission, fog.edgeFalloff);
            gpuVol.shapeType = static_cast<uint32_t>(fog.shape);
            gpuVol.blendMode = static_cast<uint32_t>(fog.blendMode);
            gpuVol.densityTextureIndex = -1;
            gpuVol.padding = 0;

            block.volumes[volumeCount] = gpuVol;
            ++volumeCount;
        }
    }

    void FogVolumeBufferManager::uploadToGPU(vk::CommandBuffer cmd) const
    {
        if (!initialized) return;

        common::recordBufferUpdate(cmd, fogVolumeBuffer, &block, HEADER_SIZE + block.count.x * sizeof(GPUFogVolume),
                                   vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);
    }
}
