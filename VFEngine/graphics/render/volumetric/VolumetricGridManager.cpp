#include "VolumetricGridManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/ImageUtilities.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/Utilities.hpp"
#include "print/Log.hpp"
#include <cstring>
#include <array>

// Windows defines MemoryBarrier as a macro
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

namespace render::volumetric
{
    VolumetricGridManager::VolumetricGridManager(core::Device& device)
        : device{device}
    {
    }

    VolumetricGridManager::~VolumetricGridManager()
    {
        if (initialized)
            cleanup();
    }

    void VolumetricGridManager::init(VolumetricQuality quality)
    {
        dims = VolumetricGridDimensions::fromQuality(quality);

        createSampler();
        createImages();
        transitionImagesToGeneral();

        // Initialize and generate fog noise texture
        fogNoise = std::make_unique<FogNoiseGenerator>(device);
        fogNoise->init();
        {
            auto& dev = device.getLogicalDevice();
            auto cmd = core::Utilities::beginSingleTimeCommands(dev, device.getStagingCommandPool());
            fogNoise->generate(cmd);
            core::Utilities::endSingleTimeCommands(device, cmd);
        }

        createParamsBuffer();
        createDescriptorSetLayout();
        createDescriptorPool();
        allocateDescriptorSet();
        writeDescriptors();

        initialized = true;
    }

    void VolumetricGridManager::cleanup()
    {
        if (!initialized)
            return;

        auto& dev = device.getLogicalDevice();

        if (descriptorPool)
        {
            dev.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
            descriptorSets[0] = nullptr;
            descriptorSets[1] = nullptr;
        }

        if (descriptorSetLayout)
        {
            dev.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        if (paramsBuffer)
        {
            paramsMapped = nullptr;
            core::BufferUtilities::destroyBuffer(dev, paramsBuffer, paramsAllocation, device.getMemoryManager());
        }

        destroyImages();

        if (fogNoise)
        {
            fogNoise->cleanup();
            fogNoise.reset();
        }

        if (trilinearSampler)
        {
            dev.destroySampler(trilinearSampler);
            trilinearSampler = nullptr;
        }

        initialized = false;
    }

    void VolumetricGridManager::recreate(VolumetricQuality quality)
    {
        cleanup();
        init(quality);
    }

    void VolumetricGridManager::swapHistory()
    {
        currentHistoryIndex = 1 - currentHistoryIndex;
    }

    void VolumetricGridManager::updateParams(const GPUVolumetricParams& params)
    {
        if (paramsMapped)
        {
            std::memcpy(paramsMapped, &params, sizeof(GPUVolumetricParams));
        }
    }

    void VolumetricGridManager::create3DImage(vk::Image& image, core::VulkanAllocation& allocation,
                                               vk::ImageView& view, vk::ImageUsageFlags usage)
    {
        auto& dev = device.getLogicalDevice();

        vk::ImageCreateInfo imageInfo{};
        imageInfo.imageType = vk::ImageType::e3D;
        imageInfo.extent = vk::Extent3D{dims.width, dims.height, dims.depth};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.format = vk::Format::eR16G16B16A16Sfloat;
        imageInfo.tiling = vk::ImageTiling::eOptimal;
        imageInfo.initialLayout = vk::ImageLayout::eUndefined;
        imageInfo.usage = usage;
        imageInfo.samples = vk::SampleCountFlagBits::e1;
        imageInfo.sharingMode = vk::SharingMode::eExclusive;

        image = dev.createImage(imageInfo);

        vk::MemoryRequirements memReqs = dev.getImageMemoryRequirements(image);
        allocation = device.getMemoryManager().allocate(memReqs, vk::MemoryPropertyFlagBits::eDeviceLocal);
        dev.bindImageMemory(image, allocation.memory, allocation.offset);

        core::ImageViewInfoRequest viewReq(dev, image);
        viewReq.format = vk::Format::eR16G16B16A16Sfloat;
        viewReq.imageType = vk::ImageViewType::e3D;
        viewReq.aspectFlags = vk::ImageAspectFlagBits::eColor;
        core::ImageUtilities::createImageView(viewReq, view);
    }

    void VolumetricGridManager::destroy3DImage(vk::Image& image, core::VulkanAllocation& allocation, vk::ImageView& view)
    {
        auto& dev = device.getLogicalDevice();

        if (view)
        {
            dev.destroyImageView(view);
            view = nullptr;
        }
        if (image)
        {
            dev.destroyImage(image);
            image = nullptr;
        }
        if (allocation.isValid())
        {
            device.getMemoryManager().free(allocation);
            allocation = {};
        }
    }

    void VolumetricGridManager::createImages()
    {
        // eTransferDst: transitionImagesToGeneral clears every volume once (VK-1805).
        const vk::ImageUsageFlags volumeUsage = vk::ImageUsageFlagBits::eStorage
                                              | vk::ImageUsageFlagBits::eSampled
                                              | vk::ImageUsageFlagBits::eTransferDst;

        create3DImage(scatteringImage, scatteringAllocation, scatteringView, volumeUsage);

        for (int i = 0; i < 2; ++i)
        {
            create3DImage(historyImages[i], historyAllocation[i], historyViews[i], volumeUsage);
        }

        create3DImage(integratedImage, integratedAllocation, integratedView, volumeUsage);
    }

    void VolumetricGridManager::transitionImagesToGeneral()
    {
        auto& dev = device.getLogicalDevice();
        auto cmd = core::Utilities::beginSingleTimeCommands(dev, device.getStagingCommandPool());

        std::array<vk::ImageMemoryBarrier, 4> barriers{};

        vk::ImageSubresourceRange subRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

        barriers[0].oldLayout = vk::ImageLayout::eUndefined;
        barriers[0].newLayout = vk::ImageLayout::eGeneral;
        barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].image = scatteringImage;
        barriers[0].subresourceRange = subRange;
        barriers[0].dstAccessMask = vk::AccessFlagBits::eTransferWrite;

        barriers[1].oldLayout = vk::ImageLayout::eUndefined;
        barriers[1].newLayout = vk::ImageLayout::eGeneral;
        barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[1].image = historyImages[0];
        barriers[1].subresourceRange = subRange;
        barriers[1].dstAccessMask = vk::AccessFlagBits::eTransferWrite;

        barriers[2].oldLayout = vk::ImageLayout::eUndefined;
        barriers[2].newLayout = vk::ImageLayout::eGeneral;
        barriers[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[2].image = historyImages[1];
        barriers[2].subresourceRange = subRange;
        barriers[2].dstAccessMask = vk::AccessFlagBits::eTransferWrite;

        barriers[3].oldLayout = vk::ImageLayout::eUndefined;
        barriers[3].newLayout = vk::ImageLayout::eGeneral;
        barriers[3].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[3].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[3].image = integratedImage;
        barriers[3].subresourceRange = subRange;
        barriers[3].dstAccessMask = vk::AccessFlagBits::eTransferWrite;

        cmd->pipelineBarrier(
            vk::PipelineStageFlagBits::eTopOfPipe,
            vk::PipelineStageFlagBits::eTransfer,
            vk::DependencyFlags{},
            {}, {},
            barriers);

        // VK-1805: give every volume defined contents before anything samples it. The images used to stay
        // undefined until the first compute dispatch, so a composite that ran first multiplied the scene by
        // whatever the fresh allocation held (zero transmittance = a black viewport), and the first temporal
        // pass blended an undefined history. Integrated = no in-scatter, full transmittance, which composites
        // as "no fog"; scattering and history = empty.
        const vk::ClearColorValue emptyVolume{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
        const vk::ClearColorValue noFog{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmd->clearColorImage(scatteringImage, vk::ImageLayout::eGeneral, emptyVolume, subRange);
        cmd->clearColorImage(historyImages[0], vk::ImageLayout::eGeneral, emptyVolume, subRange);
        cmd->clearColorImage(historyImages[1], vk::ImageLayout::eGeneral, emptyVolume, subRange);
        cmd->clearColorImage(integratedImage, vk::ImageLayout::eGeneral, noFog, subRange);

        const vk::MemoryBarrier clearedBarrier{
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite
        };
        cmd->pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
            vk::DependencyFlags{},
            clearedBarrier, {}, {});

        core::Utilities::endSingleTimeCommands(device, cmd);
    }

    void VolumetricGridManager::destroyImages()
    {
        destroy3DImage(scatteringImage, scatteringAllocation, scatteringView);
        for (int i = 0; i < 2; ++i)
            destroy3DImage(historyImages[i], historyAllocation[i], historyViews[i]);
        destroy3DImage(integratedImage, integratedAllocation, integratedView);
    }

    void VolumetricGridManager::createSampler()
    {
        vk::SamplerCreateInfo samplerInfo{};
        samplerInfo.magFilter = vk::Filter::eLinear;
        samplerInfo.minFilter = vk::Filter::eLinear;
        samplerInfo.mipmapMode = vk::SamplerMipmapMode::eLinear;
        samplerInfo.addressModeU = vk::SamplerAddressMode::eClampToEdge;
        samplerInfo.addressModeV = vk::SamplerAddressMode::eClampToEdge;
        samplerInfo.addressModeW = vk::SamplerAddressMode::eClampToEdge;
        samplerInfo.anisotropyEnable = VK_FALSE;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;

        trilinearSampler = device.getLogicalDevice().createSampler(samplerInfo);
    }

    void VolumetricGridManager::createParamsBuffer()
    {
        auto& dev = device.getLogicalDevice();

        core::BufferInfoRequest bufReq(dev, device.getPhysicalDevice());
        bufReq.size = sizeof(GPUVolumetricParams);
        bufReq.usage = vk::BufferUsageFlagBits::eUniformBuffer;
        bufReq.properties = vk::MemoryPropertyFlagBits::eHostVisible
                          | vk::MemoryPropertyFlagBits::eHostCoherent;

        core::BufferUtilities::createBuffer(bufReq, paramsBuffer, paramsAllocation, device.getMemoryManager());
        paramsMapped = paramsAllocation.mappedPtr;

        GPUVolumetricParams defaultParams{};
        std::memcpy(paramsMapped, &defaultParams, sizeof(GPUVolumetricParams));
    }

    void VolumetricGridManager::createDescriptorSetLayout()
    {
        std::array<vk::DescriptorSetLayoutBinding, 6> bindings{};

        // Binding 0: Params UBO
        bindings[0].binding = 0;
        bindings[0].descriptorType = vk::DescriptorType::eUniformBuffer;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = vk::ShaderStageFlagBits::eCompute;

        // Binding 1: Scattering volume (storage image, write)
        bindings[1].binding = 1;
        bindings[1].descriptorType = vk::DescriptorType::eStorageImage;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = vk::ShaderStageFlagBits::eCompute;

        // Binding 2: History read (combined image sampler)
        bindings[2].binding = 2;
        bindings[2].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = vk::ShaderStageFlagBits::eCompute;

        // Binding 3: History write (storage image)
        bindings[3].binding = 3;
        bindings[3].descriptorType = vk::DescriptorType::eStorageImage;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags = vk::ShaderStageFlagBits::eCompute;

        // Binding 4: Integrated output (storage image)
        bindings[4].binding = 4;
        bindings[4].descriptorType = vk::DescriptorType::eStorageImage;
        bindings[4].descriptorCount = 1;
        bindings[4].stageFlags = vk::ShaderStageFlagBits::eCompute;

        // Binding 5: 3D fog noise texture (combined image sampler)
        bindings[5].binding = 5;
        bindings[5].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        bindings[5].descriptorCount = 1;
        bindings[5].stageFlags = vk::ShaderStageFlagBits::eCompute;

        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
        layoutInfo.pBindings = bindings.data();

        descriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);
    }

    void VolumetricGridManager::createDescriptorPool()
    {
        std::array<vk::DescriptorPoolSize, 3> poolSizes{};

        poolSizes[0].type = vk::DescriptorType::eUniformBuffer;
        poolSizes[0].descriptorCount = 2; // 1 per set x 2 sets

        poolSizes[1].type = vk::DescriptorType::eStorageImage;
        poolSizes[1].descriptorCount = 6; // (scattering + history write + integrated) x 2 sets

        poolSizes[2].type = vk::DescriptorType::eCombinedImageSampler;
        poolSizes[2].descriptorCount = 4; // (history read + noise) x 2 sets

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();

        descriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
    }

    void VolumetricGridManager::allocateDescriptorSet()
    {
        std::array<vk::DescriptorSetLayout, 2> layouts = {descriptorSetLayout, descriptorSetLayout};

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 2;
        allocInfo.pSetLayouts = layouts.data();

        auto sets = device.getLogicalDevice().allocateDescriptorSets(allocInfo);
        descriptorSets[0] = sets[0];
        descriptorSets[1] = sets[1];
    }

    void VolumetricGridManager::writeDescriptors()
    {
        auto& dev = device.getLogicalDevice();

        // Shared descriptors (same for both sets)
        vk::DescriptorBufferInfo bufferInfo{};
        bufferInfo.buffer = paramsBuffer;
        bufferInfo.offset = 0;
        bufferInfo.range = sizeof(GPUVolumetricParams);

        vk::DescriptorImageInfo scatteringInfo{};
        scatteringInfo.imageView = scatteringView;
        scatteringInfo.imageLayout = vk::ImageLayout::eGeneral;

        vk::DescriptorImageInfo integratedInfo{};
        integratedInfo.imageView = integratedView;
        integratedInfo.imageLayout = vk::ImageLayout::eGeneral;

        // Write both descriptor sets, each with its own history read/write config
        // descriptorSets[i] is used when currentHistoryIndex == i:
        //   historyRead = historyViews[1-i] (previous), historyWrite = historyViews[i] (current)
        // Fog noise texture info
        vk::DescriptorImageInfo fogNoiseInfo{};
        if (fogNoise && fogNoise->isGenerated())
        {
            fogNoiseInfo.imageView = fogNoise->getNoiseView();
            fogNoiseInfo.imageLayout = vk::ImageLayout::eGeneral;
            fogNoiseInfo.sampler = fogNoise->getNoiseSampler();
        }

        for (uint32_t i = 0; i < 2; ++i)
        {
            vk::DescriptorImageInfo historyReadInfo{};
            historyReadInfo.imageView = historyViews[1 - i];
            historyReadInfo.imageLayout = vk::ImageLayout::eGeneral;
            historyReadInfo.sampler = trilinearSampler;

            vk::DescriptorImageInfo historyWriteInfo{};
            historyWriteInfo.imageView = historyViews[i];
            historyWriteInfo.imageLayout = vk::ImageLayout::eGeneral;

            std::array<vk::WriteDescriptorSet, 6> writes{};

            writes[0].dstSet = descriptorSets[i];
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eUniformBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &bufferInfo;

            writes[1].dstSet = descriptorSets[i];
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eStorageImage;
            writes[1].descriptorCount = 1;
            writes[1].pImageInfo = &scatteringInfo;

            writes[2].dstSet = descriptorSets[i];
            writes[2].dstBinding = 2;
            writes[2].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            writes[2].descriptorCount = 1;
            writes[2].pImageInfo = &historyReadInfo;

            writes[3].dstSet = descriptorSets[i];
            writes[3].dstBinding = 3;
            writes[3].descriptorType = vk::DescriptorType::eStorageImage;
            writes[3].descriptorCount = 1;
            writes[3].pImageInfo = &historyWriteInfo;

            writes[4].dstSet = descriptorSets[i];
            writes[4].dstBinding = 4;
            writes[4].descriptorType = vk::DescriptorType::eStorageImage;
            writes[4].descriptorCount = 1;
            writes[4].pImageInfo = &integratedInfo;

            writes[5].dstSet = descriptorSets[i];
            writes[5].dstBinding = 5;
            writes[5].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            writes[5].descriptorCount = 1;
            writes[5].pImageInfo = &fogNoiseInfo;

            dev.updateDescriptorSets(writes, nullptr);
        }
    }
}
