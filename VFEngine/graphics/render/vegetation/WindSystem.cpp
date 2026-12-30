#include "WindSystem.hpp"
#include "../../../utilities/vegetation/WindConfig.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../common/UniformBufferUpdate.hpp"

namespace render::vegetation
{
    WindSystem::~WindSystem()
    {
        cleanup();
    }

    void WindSystem::init(core::Device& device)
    {
        this->device = &device;

        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();

        core::BufferInfoRequest request(logicalDevice, physicalDevice);
        request.size = sizeof(GPUWindData);
        // eUniformBuffer for the grass pipeline's set-2 UBO; eStorageBuffer so the GPU-driven
        // mesh pipeline (VK-1580 foliage wind) can bind the same buffer as an SSBO at set-1
        // binding 7 without a uniform-buffer-update-after-bind device-feature dependency.
        request.usage = vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                        vk::BufferUsageFlagBits::eTransferDst;
        request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;

        core::BufferUtilities::createBuffer(request, buffer, allocation, device.getMemoryManager());

        // Create descriptor set layout (single UBO binding)
        vk::DescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = vk::DescriptorType::eUniformBuffer;
        binding.descriptorCount = 1;
        binding.stageFlags = vk::ShaderStageFlagBits::eTaskEXT |
                             vk::ShaderStageFlagBits::eMeshEXT |
                             vk::ShaderStageFlagBits::eFragment;

        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;
        descriptorSetLayout = logicalDevice.createDescriptorSetLayout(layoutInfo);

        // Create descriptor pool
        vk::DescriptorPoolSize poolSize{};
        poolSize.type = vk::DescriptorType::eUniformBuffer;
        poolSize.descriptorCount = 1;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        descriptorPool = logicalDevice.createDescriptorPool(poolInfo);

        // Allocate descriptor set
        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;
        auto sets = logicalDevice.allocateDescriptorSets(allocInfo);
        descriptorSet = sets[0];

        // Write descriptor
        vk::DescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = buffer;
        bufferInfo.offset = 0;
        bufferInfo.range = sizeof(GPUWindData);

        vk::WriteDescriptorSet write{};
        write.dstSet = descriptorSet;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = vk::DescriptorType::eUniformBuffer;
        write.pBufferInfo = &bufferInfo;

        logicalDevice.updateDescriptorSets(write, {});

        // No wind until the first recordUpload(): a render texture may draw before it.
        core::BufferUtilities::copyToBuffer(logicalDevice, physicalDevice, device.getGraphicsQueue(),
                                            device.getStagingCommandPool(), buffer, &data, sizeof(data));
    }

    void WindSystem::update(double shaderTime, const ::vegetation::WindConfig& config)
    {
        glm::vec3 normalizedDir = glm::length(config.direction) > 0.0f
            ? glm::normalize(config.direction)
            : glm::vec3(1.0f, 0.0f, 0.0f);

        phases.advance(clock.advance(shaderTime), config.speed, config.gustFrequency);

        data.directionAndSpeed = glm::vec4(normalizedDir, config.speed);
        data.gustParams = glm::vec4(config.gustStrength, config.gustFrequency, config.turbulenceScale, 0.0f);
        data.windPhases = glm::vec4(static_cast<float>(phases.sway), static_cast<float>(phases.gust),
                                    static_cast<float>(phases.turbulence), 0.0f);
    }

    void WindSystem::recordUpload(vk::CommandBuffer cmd) const
    {
        if (!device)
        {
            return;
        }

        // The grass reads it as a uniform buffer, the scene meshes as a storage buffer.
        common::recordBufferUpdate(cmd, buffer, &data, sizeof(data),
                                   vk::PipelineStageFlagBits::eTaskShaderEXT | vk::PipelineStageFlagBits::eMeshShaderEXT |
                                   vk::PipelineStageFlagBits::eFragmentShader,
                                   vk::AccessFlagBits::eUniformRead | vk::AccessFlagBits::eShaderRead);
    }

    void WindSystem::cleanup()
    {
        if (!device)
        {
            return;
        }

        const auto& logicalDevice = device->getLogicalDevice();

        if (descriptorPool)
        {
            logicalDevice.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }
        if (descriptorSetLayout)
        {
            logicalDevice.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        core::BufferUtilities::destroyBuffer(logicalDevice, buffer, allocation, device->getMemoryManager());
        device = nullptr;
    }
}
