#include "ProbeStorageBuffer.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../common/UniformBufferUpdate.hpp"
#include "print/Log.hpp"
#include <cstring>

namespace render::gi
{
    ProbeStorageBuffer::ProbeStorageBuffer(core::Device& device)
        : device(device)
    {
    }

    ProbeStorageBuffer::~ProbeStorageBuffer()
    {
        cleanup();
    }

    void ProbeStorageBuffer::init(uint32_t maxProbes, uint32_t maxCascades)
    {
        if (initialized)
        {
            cleanup();
        }

        probeCount = maxProbes;
        cascadeCount = maxCascades;
        currentReadBuffer = 0;

        createBuffers();
        createDescriptorLayouts();
        createDescriptorPool();
        allocateDescriptorSets();
        updateDescriptors();

        initialized = true;
        vfLogInfo("ProbeStorageBuffer: Initialized with {} probes, {} cascades ({} KB)",
                  probeCount, cascadeCount,
                  (probeCount * sizeof(ProbeData) * 2 + sizeof(CascadeInfoBlock)) / 1024);
    }

    void ProbeStorageBuffer::cleanup()
    {
        if (!initialized)
        {
            return;
        }

        vk::Device vkDevice = device.getLogicalDevice();
        vkDevice.waitIdle();

        if (descriptorPool)
        {
            vkDevice.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }
        if (probeDataLayout)
        {
            vkDevice.destroyDescriptorSetLayout(probeDataLayout);
            probeDataLayout = nullptr;
        }
        if (cascadeInfoLayout)
        {
            vkDevice.destroyDescriptorSetLayout(cascadeInfoLayout);
            cascadeInfoLayout = nullptr;
        }
        if (samplingLayout)
        {
            vkDevice.destroyDescriptorSetLayout(samplingLayout);
            samplingLayout = nullptr;
        }
        if (computeSamplingLayout)
        {
            vkDevice.destroyDescriptorSetLayout(computeSamplingLayout);
            computeSamplingLayout = nullptr;
        }

        destroyBuffers();
        initialized = false;
    }

    void ProbeStorageBuffer::createBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();
        const auto& physicalDevice = device.getPhysicalDevice();

        vk::DeviceSize probeBufferSize = probeCount * sizeof(ProbeData);

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = probeBufferSize;
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, probeBufferA, probeAllocationA, device.getMemoryManager());
        }

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = probeBufferSize;
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, probeBufferB, probeAllocationB, device.getMemoryManager());
        }

        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = probeBufferSize;
            request.usage = vk::BufferUsageFlagBits::eTransferSrc;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, probeStagingBuffer, probeStagingAllocation, device.getMemoryManager());
            probeStagingMapped = probeStagingAllocation.mappedPtr;

            std::memset(probeStagingMapped, 0, probeBufferSize);
        }

        // Cascade info UBO (16 bytes header + cascade data)
        {
            core::BufferInfoRequest request(logicalDevice, physicalDevice);
            request.size = sizeof(CascadeInfoBlock);
            request.usage = vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                            vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, cascadeInfoBuffer, cascadeInfoAllocation, device.getMemoryManager());

            // No cascades until the first recordCascadeInfo(): a render texture may sample the set before it.
            cascadeBlock = {};
            core::BufferUtilities::copyToBuffer(logicalDevice, physicalDevice, device.getGraphicsQueue(),
                                                device.getStagingCommandPool(), cascadeInfoBuffer,
                                                &cascadeBlock, sizeof(cascadeBlock));
        }
    }

    void ProbeStorageBuffer::destroyBuffers()
    {
        const auto& logicalDevice = device.getLogicalDevice();

        probeStagingMapped = nullptr;

        core::BufferUtilities::destroyBuffer(logicalDevice, probeBufferA, probeAllocationA, device.getMemoryManager());
        core::BufferUtilities::destroyBuffer(logicalDevice, probeBufferB, probeAllocationB, device.getMemoryManager());
        core::BufferUtilities::destroyBuffer(logicalDevice, probeStagingBuffer, probeStagingAllocation, device.getMemoryManager());
        core::BufferUtilities::destroyBuffer(logicalDevice, cascadeInfoBuffer, cascadeInfoAllocation, device.getMemoryManager());
    }

    void ProbeStorageBuffer::createDescriptorLayouts()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        // Probe data layout: binding 0 = read SSBO, binding 1 = write SSBO
        {
            std::array<vk::DescriptorSetLayoutBinding, 2> bindings{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eVertex;

            bindings[1].binding = 1;
            bindings[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = vk::ShaderStageFlagBits::eCompute;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
            layoutInfo.pBindings = bindings.data();
            probeDataLayout = vkDevice.createDescriptorSetLayout(layoutInfo);
        }

        {
            vk::DescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = vk::DescriptorType::eUniformBuffer;
            binding.descriptorCount = 1;
            binding.stageFlags = vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eVertex;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &binding;
            cascadeInfoLayout = vkDevice.createDescriptorSetLayout(layoutInfo);
        }

        // Sampling layout for fragment shaders: binding 0 = probe read SSBO, binding 1 = cascade SSBO
        {
            std::array<vk::DescriptorSetLayoutBinding, 2> bindings{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = vk::ShaderStageFlagBits::eFragment;

            bindings[1].binding = 1;
            bindings[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = vk::ShaderStageFlagBits::eFragment;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
            layoutInfo.pBindings = bindings.data();
            samplingLayout = vkDevice.createDescriptorSetLayout(layoutInfo);
        }

        // Compute sampling layout: same bindings but with eCompute stage flags
        {
            std::array<vk::DescriptorSetLayoutBinding, 2> bindings{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = vk::ShaderStageFlagBits::eCompute;

            bindings[1].binding = 1;
            bindings[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = vk::ShaderStageFlagBits::eCompute;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
            layoutInfo.pBindings = bindings.data();
            computeSamplingLayout = vkDevice.createDescriptorSetLayout(layoutInfo);
        }
    }

    void ProbeStorageBuffer::createDescriptorPool()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        std::array<vk::DescriptorPoolSize, 2> poolSizes{};
        poolSizes[0].type = vk::DescriptorType::eStorageBuffer;
        poolSizes[0].descriptorCount = 12; // 2 per probe set x 2 + 2 per sampling set x 2 + 2 per compute sampling x 2
        poolSizes[1].type = vk::DescriptorType::eUniformBuffer;
        poolSizes[1].descriptorCount = 1;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.maxSets = 7; // 2 probe sets + 1 cascade + 2 sampling sets + 2 compute sampling sets
        poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();

        descriptorPool = vkDevice.createDescriptorPool(poolInfo);
    }

    void ProbeStorageBuffer::allocateDescriptorSets()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        // Probe data set A (reads from A, writes to B)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &probeDataLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            probeDataDescSetA = sets[0];
        }

        // Probe data set B (reads from B, writes to A)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &probeDataLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            probeDataDescSetB = sets[0];
        }

        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &cascadeInfoLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            cascadeInfoDescSet = sets[0];
        }

        // Sampling set A (reads from probe A + cascade)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &samplingLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            samplingDescSetA = sets[0];
        }

        // Sampling set B (reads from probe B + cascade)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &samplingLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            samplingDescSetB = sets[0];
        }

        // Compute sampling set A (reads from probe A + cascade, compute stage)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &computeSamplingLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            computeSamplingDescSetA = sets[0];
        }

        // Compute sampling set B (reads from probe B + cascade, compute stage)
        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &computeSamplingLayout;
            auto sets = vkDevice.allocateDescriptorSets(allocInfo);
            computeSamplingDescSetB = sets[0];
        }
    }

    void ProbeStorageBuffer::updateDescriptors()
    {
        vk::Device vkDevice = device.getLogicalDevice();
        vk::DeviceSize probeBufferSize = probeCount * sizeof(ProbeData);

        // Set A: read=A, write=B
        {
            std::array<vk::DescriptorBufferInfo, 2> bufferInfos{};
            bufferInfos[0] = vk::DescriptorBufferInfo(probeBufferA, 0, probeBufferSize);
            bufferInfos[1] = vk::DescriptorBufferInfo(probeBufferB, 0, probeBufferSize);

            std::array<vk::WriteDescriptorSet, 2> writes{};
            for (uint32_t i = 0; i < 2; ++i)
            {
                writes[i].dstSet = probeDataDescSetA;
                writes[i].dstBinding = i;
                writes[i].descriptorType = vk::DescriptorType::eStorageBuffer;
                writes[i].descriptorCount = 1;
                writes[i].pBufferInfo = &bufferInfos[i];
            }
            vkDevice.updateDescriptorSets(writes, {});
        }

        // Set B: read=B, write=A
        {
            std::array<vk::DescriptorBufferInfo, 2> bufferInfos{};
            bufferInfos[0] = vk::DescriptorBufferInfo(probeBufferB, 0, probeBufferSize);
            bufferInfos[1] = vk::DescriptorBufferInfo(probeBufferA, 0, probeBufferSize);

            std::array<vk::WriteDescriptorSet, 2> writes{};
            for (uint32_t i = 0; i < 2; ++i)
            {
                writes[i].dstSet = probeDataDescSetB;
                writes[i].dstBinding = i;
                writes[i].descriptorType = vk::DescriptorType::eStorageBuffer;
                writes[i].descriptorCount = 1;
                writes[i].pBufferInfo = &bufferInfos[i];
            }
            vkDevice.updateDescriptorSets(writes, {});
        }

        {
            vk::DescriptorBufferInfo bufferInfo(cascadeInfoBuffer, 0, sizeof(CascadeInfoBlock));

            vk::WriteDescriptorSet write{};
            write.dstSet = cascadeInfoDescSet;
            write.dstBinding = 0;
            write.descriptorType = vk::DescriptorType::eUniformBuffer;
            write.descriptorCount = 1;
            write.pBufferInfo = &bufferInfo;
            vkDevice.updateDescriptorSets(1, &write, 0, nullptr);
        }

        // Sampling set A: probe read from A + cascade info as SSBO
        {
            vk::DescriptorBufferInfo probeInfo(probeBufferA, 0, probeBufferSize);
            vk::DescriptorBufferInfo cascadeInfo(cascadeInfoBuffer, 0, sizeof(CascadeInfoBlock));

            std::array<vk::WriteDescriptorSet, 2> writes{};
            writes[0].dstSet = samplingDescSetA;
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &probeInfo;

            writes[1].dstSet = samplingDescSetA;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[1].descriptorCount = 1;
            writes[1].pBufferInfo = &cascadeInfo;

            vkDevice.updateDescriptorSets(writes, {});
        }

        // Sampling set B: probe read from B + cascade info as SSBO
        {
            vk::DescriptorBufferInfo probeInfo(probeBufferB, 0, probeBufferSize);
            vk::DescriptorBufferInfo cascadeInfo(cascadeInfoBuffer, 0, sizeof(CascadeInfoBlock));

            std::array<vk::WriteDescriptorSet, 2> writes{};
            writes[0].dstSet = samplingDescSetB;
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &probeInfo;

            writes[1].dstSet = samplingDescSetB;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[1].descriptorCount = 1;
            writes[1].pBufferInfo = &cascadeInfo;

            vkDevice.updateDescriptorSets(writes, {});
        }

        // Compute sampling set A: same data, compute-compatible layout
        {
            vk::DescriptorBufferInfo probeInfo(probeBufferA, 0, probeBufferSize);
            vk::DescriptorBufferInfo cascadeInfo(cascadeInfoBuffer, 0, sizeof(CascadeInfoBlock));

            std::array<vk::WriteDescriptorSet, 2> writes{};
            writes[0].dstSet = computeSamplingDescSetA;
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &probeInfo;

            writes[1].dstSet = computeSamplingDescSetA;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[1].descriptorCount = 1;
            writes[1].pBufferInfo = &cascadeInfo;

            vkDevice.updateDescriptorSets(writes, {});
        }

        // Compute sampling set B: same data, compute-compatible layout
        {
            vk::DescriptorBufferInfo probeInfo(probeBufferB, 0, probeBufferSize);
            vk::DescriptorBufferInfo cascadeInfo(cascadeInfoBuffer, 0, sizeof(CascadeInfoBlock));

            std::array<vk::WriteDescriptorSet, 2> writes{};
            writes[0].dstSet = computeSamplingDescSetB;
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &probeInfo;

            writes[1].dstSet = computeSamplingDescSetB;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[1].descriptorCount = 1;
            writes[1].pBufferInfo = &cascadeInfo;

            vkDevice.updateDescriptorSets(writes, {});
        }
    }

    void ProbeStorageBuffer::setCascadeInfo(const std::vector<CascadeLevel>& cascades)
    {
        const size_t count = std::min(cascades.size(), cascadeBlock.cascades.size());
        cascadeBlock.count.x = static_cast<uint32_t>(count);

        for (size_t i = 0; i < count; ++i)
        {
            GPUCascadeInfo& gpuCascade = cascadeBlock.cascades[i];
            gpuCascade.gridOriginSpacing = glm::vec4(cascades[i].gridOrigin, cascades[i].spacing);
            gpuCascade.gridDimsOffset = glm::ivec4(cascades[i].gridDimensions, static_cast<int>(cascades[i].probeOffset));
        }
    }

    void ProbeStorageBuffer::recordCascadeInfo(vk::CommandBuffer cmd) const
    {
        if (!initialized)
        {
            return;
        }

        common::recordBufferUpdate(cmd, cascadeInfoBuffer, &cascadeBlock, sizeof(cascadeBlock),
                                   core::sharedStages(device.getQueueFamilyIndices(),
                                                      vk::PipelineStageFlagBits::eComputeShader |
                                                      vk::PipelineStageFlagBits::eVertexShader |
                                                      vk::PipelineStageFlagBits::eFragmentShader),
                                   vk::AccessFlagBits::eUniformRead | vk::AccessFlagBits::eShaderRead);
    }

    void ProbeStorageBuffer::uploadToGPU(vk::CommandBuffer cmd)
    {
        if (!initialized)
        {
            return;
        }

        vk::DeviceSize probeBufferSize = probeCount * sizeof(ProbeData);

        // Copy staging to both probe buffers (initial zero-fill)
        vk::BufferCopy copyRegion{0, 0, probeBufferSize};
        cmd.copyBuffer(probeStagingBuffer, probeBufferA, copyRegion);
        cmd.copyBuffer(probeStagingBuffer, probeBufferB, copyRegion);
    }

    void ProbeStorageBuffer::swapBuffers()
    {
        currentReadBuffer = 1 - currentReadBuffer;
    }
}
