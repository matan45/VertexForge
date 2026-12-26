#include "MaterialTextureCache.hpp"
#include "../../core/Device.hpp"
#include "../../core/Texture.hpp"
#include "../../core/TextureReloadSource.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/ImageUtilities.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include "material/MaterialTypes.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "asset/AssetRef.hpp"
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <utility>
#include <vector>

namespace render::mesh
{
    MaterialTextureCache::MaterialTextureCache(core::Device& device)
        : device(device)
    {
    }

    MaterialTextureCache::~MaterialTextureCache()
    {
        cleanUp();
    }

    void MaterialTextureCache::init(vk::CommandPool cmdPool)
    {
        commandPool = cmdPool;
    }

    void MaterialTextureCache::initDescriptorResources(vk::DescriptorSetLayout layout)
    {
        descriptorSetLayout = layout;

        if (!descriptorPoolCreated)
        {
            createDescriptorPool();
        }

        if (!defaultTextureCreated)
        {
            if (commandPool)
            {
                createDefaultTexture();
            }
            else
            {
                vfLogWarning("MaterialTextureCache: commandPool not set, cannot create default texture");
            }
        }
    }

    void MaterialTextureCache::createDescriptorPool()
    {
        vk::DescriptorPoolSize poolSize{};
        poolSize.type = vk::DescriptorType::eCombinedImageSampler;
        poolSize.descriptorCount = MAX_MATERIAL_DESCRIPTOR_SETS * material::MAX_MATERIAL_TEXTURES;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        poolInfo.maxSets = MAX_MATERIAL_DESCRIPTOR_SETS;

        descriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
        descriptorPoolCreated = true;
    }

    vk::DescriptorSet MaterialTextureCache::allocateDescriptorSet()
    {
        if (!descriptorPoolCreated || !descriptorSetLayout)
        {
            vfLogError("Cannot allocate descriptor set: pool or layout not initialized");
            return nullptr;
        }

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        auto sets = device.getLogicalDevice().allocateDescriptorSets(allocInfo);
        return sets[0];
    }

    void MaterialTextureCache::updateMaterialDescriptorSet(vk::DescriptorSet set, const MaterialTexturePaths& textures)
    {
        if (!defaultTextureCreated && commandPool)
        {
            createDefaultTexture();
        }
        
        if (!defaultTextureCreated || !defaultTexture.view || !defaultTexture.sampler)
        {
            vfLogError("Cannot update material descriptor set: default texture not available");
            return;
        }

        std::array<vk::DescriptorImageInfo, material::MAX_MATERIAL_TEXTURES> imageInfos;

        auto getViewSampler = [this](const std::string& path) -> std::pair<vk::ImageView, vk::Sampler>
        {
            if (path.empty())
            {
                return {defaultTexture.view, defaultTexture.sampler};
            }
            auto it = textureCache.find(path);
            if (it != textureCache.end() && it->second)
            {
                return {it->second->getImageView(), it->second->getSampler()};
            }
            return {defaultTexture.view, defaultTexture.sampler};
        };
        
        for (int i = 0; i < material::MAX_MATERIAL_TEXTURES; ++i)
        {
            auto [view, sampler] = getViewSampler(textures.getPath(i));
            imageInfos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            imageInfos[i].imageView = view;
            imageInfos[i].sampler = sampler;
        }

        vk::WriteDescriptorSet writeSet{};
        writeSet.dstSet = set;
        writeSet.dstBinding = 0;
        writeSet.dstArrayElement = 0;
        writeSet.descriptorType = vk::DescriptorType::eCombinedImageSampler;
        writeSet.descriptorCount = material::MAX_MATERIAL_TEXTURES;
        writeSet.pImageInfo = imageInfos.data();

        device.getLogicalDevice().updateDescriptorSets(writeSet, nullptr);
    }

    vk::DescriptorSet MaterialTextureCache::getOrCreateMaterialDescriptorSet(
        const std::string& materialPath,
        const MaterialTexturePaths& textures)
    {
        if (!descriptorPoolCreated)
        {
            vfLogWarning("Descriptor pool not initialized, cannot create material descriptor set");
            return nullptr;
        }

        // Check cache first
        auto it = materialDescriptorSets.find(materialPath);
        if (it != materialDescriptorSets.end())
        {
            return it->second;
        }
        
        for (int i = 0; i < material::MAX_MATERIAL_TEXTURES; ++i)
        {
            const std::string& path = textures.getPath(i);
            if (!path.empty())
            {
                // Color textures (albedo, emission) use sRGB format for automatic gamma conversion;
                // data textures (normal, ORM, metallic, roughness, AO, height) use linear Unorm
                bool isSrgbSlot = (i == 0 || i == 6); // 0=albedo, 6=emission
                vk::Format slotFormat = isSrgbSlot ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
                loadTexture(path, slotFormat);
            }
        }

        // Register texture dependencies so textures stay alive while material is tracked
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        auto matGUID = asset::AssetRef::fromPath(materialPath).getGUID();
        if (lifecycle.isTracked(matGUID))
        {
            for (int i = 0; i < material::MAX_MATERIAL_TEXTURES; ++i)
            {
                const std::string& path = textures.getPath(i);
                if (!path.empty())
                {
                    lifecycle.addDependency(matGUID, asset::AssetRef::fromPath(path).getGUID(), resource::AssetType::Texture);
                }
            }
        }

        vk::DescriptorSet set = allocateDescriptorSet();
        if (!set)
        {
            vfLogError("Failed to allocate descriptor set for material: {}", materialPath);
            return nullptr;
        }

        updateMaterialDescriptorSet(set, textures);
        materialDescriptorSets[materialPath] = set;

        return set;
    }

    void MaterialTextureCache::invalidateMaterialDescriptorSet(const std::string& materialPath)
    {
        auto it = materialDescriptorSets.find(materialPath);
        if (it != materialDescriptorSets.end())
        {
            if (descriptorPool && it->second)
            {
                device.getLogicalDevice().freeDescriptorSets(descriptorPool, it->second);
            }
            materialDescriptorSets.erase(it);
            vfLogInfo("Invalidated descriptor set for material: {}", materialPath);
        }
    }

    void MaterialTextureCache::freeMaterialDescriptorSets()
    {
        for (auto& [path, set] : materialDescriptorSets)
        {
            if (descriptorPool && set)
            {
                device.getLogicalDevice().freeDescriptorSets(descriptorPool, set);
            }
        }
        materialDescriptorSets.clear();
    }

    void MaterialTextureCache::resetDescriptorResources()
    {
        if (descriptorPoolCreated && descriptorPool)
        {
            freeMaterialDescriptorSets();

            device.getLogicalDevice().destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }

        // Reset state so initDescriptorResources will recreate
        descriptorPoolCreated = false;
        descriptorSetLayout = nullptr;
        vfLogInfo("Reset MaterialTextureCache descriptor resources");
    }

    vk::ImageView MaterialTextureCache::getViewForPath(const std::string& path) const
    {
        if (path.empty()) return defaultTexture.view;
        auto it = textureCache.find(path);
        if (it != textureCache.end() && it->second)
        {
            return it->second->getImageView();
        }
        return defaultTexture.view;
    }

    vk::Sampler MaterialTextureCache::getSamplerForPath(const std::string& path) const
    {
        if (path.empty()) return defaultTexture.sampler;
        auto it = textureCache.find(path);
        if (it != textureCache.end() && it->second)
        {
            return it->second->getSampler();
        }
        return defaultTexture.sampler;
    }

    void MaterialTextureCache::cleanUp()
    {
        if (descriptorPoolCreated && descriptorPool)
        {
            freeMaterialDescriptorSets();
            device.getLogicalDevice().destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
            descriptorPoolCreated = false;
        }

        // Texture objects clean themselves up via destructor
        textureCache.clear();
        failedPaths.clear();

        if (defaultTextureCreated)
        {
            if (defaultTexture.sampler) device.getLogicalDevice().destroySampler(defaultTexture.sampler);
            if (defaultTexture.view) device.getLogicalDevice().destroyImageView(defaultTexture.view);
            if (defaultTexture.image) device.getLogicalDevice().destroyImage(defaultTexture.image);
            if (defaultTexture.allocation) { device.getMemoryManager().free(defaultTexture.allocation); defaultTexture.allocation = {}; }
            defaultTexture = {};
            defaultTextureCreated = false;
        }
    }

    void MaterialTextureCache::createDefaultTexture()
    {
        if (defaultTextureCreated) return;

        core::ImageInfoRequest imageInfo(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            DEFAULT_TEXTURE_SIZE, DEFAULT_TEXTURE_SIZE, 1, 1,
            vk::Format::eR8G8B8A8Unorm,
            vk::ImageTiling::eOptimal,
            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        core::ImageUtilities::createImage(imageInfo, defaultTexture.image, defaultTexture.allocation, device.getMemoryManager());

        // Create staging buffer and copy
        constexpr vk::DeviceSize imageSize = sizeof(DEFAULT_TEXTURE_PIXELS);
        vk::Buffer stagingBuffer;
        core::VulkanAllocation stagingAllocation;

        core::BufferInfoRequest stagingRequest(device.getLogicalDevice(), device.getPhysicalDevice());
        stagingRequest.size = imageSize;
        stagingRequest.usage = vk::BufferUsageFlagBits::eTransferSrc;
        stagingRequest.properties = vk::MemoryPropertyFlagBits::eHostVisible |
            vk::MemoryPropertyFlagBits::eHostCoherent;
        core::BufferUtilities::createBuffer(stagingRequest, stagingBuffer, stagingAllocation, device.getMemoryManager());

        void* data = stagingAllocation.mappedPtr;
        memcpy(data, DEFAULT_TEXTURE_PIXELS.data(), static_cast<size_t>(imageSize));

        // Transition and copy
        vk::CommandBufferAllocateInfo cmdAllocInfo{};
        cmdAllocInfo.level = vk::CommandBufferLevel::ePrimary;
        cmdAllocInfo.commandPool = commandPool;
        cmdAllocInfo.commandBufferCount = 1;
        auto cmdBuffers = device.getLogicalDevice().allocateCommandBuffers(cmdAllocInfo);
        vk::CommandBuffer cmd = cmdBuffers[0];

        vk::CommandBufferBeginInfo beginInfo{};
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        cmd.begin(beginInfo);

        vk::ImageMemoryBarrier barrier{};
        barrier.oldLayout = vk::ImageLayout::eUndefined;
        barrier.newLayout = vk::ImageLayout::eTransferDstOptimal;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = defaultTexture.image;
        barrier.subresourceRange.aspectMask = vk::ImageAspectFlagBits::eColor;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = {};
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;

        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer,
                            {}, nullptr, nullptr, barrier);

        vk::BufferImageCopy copyRegion{};
        copyRegion.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;
        copyRegion.imageSubresource.mipLevel = 0;
        copyRegion.imageSubresource.baseArrayLayer = 0;
        copyRegion.imageSubresource.layerCount = 1;
        copyRegion.imageExtent = vk::Extent3D{DEFAULT_TEXTURE_SIZE, DEFAULT_TEXTURE_SIZE, 1};
        cmd.copyBufferToImage(stagingBuffer, defaultTexture.image, vk::ImageLayout::eTransferDstOptimal, copyRegion);

        barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
        barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader,
                            {}, nullptr, nullptr, barrier);

        cmd.end();

        vk::SubmitInfo submitInfo{};
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &cmd;
        device.submitGraphics(submitInfo);
        device.waitGraphicsIdle();

        device.getLogicalDevice().freeCommandBuffers(commandPool, cmd);
        core::BufferUtilities::destroyBuffer(device.getLogicalDevice(), stagingBuffer, stagingAllocation, device.getMemoryManager());
        
        core::ImageViewInfoRequest viewInfo(
            device.getLogicalDevice(),
            defaultTexture.image,
            vk::Format::eR8G8B8A8Unorm,
            vk::ImageAspectFlagBits::eColor,
            vk::ImageViewType::e2D
        );
        core::ImageUtilities::createImageView(viewInfo, defaultTexture.view);
        
        vk::SamplerCreateInfo samplerInfo{};
        samplerInfo.magFilter = vk::Filter::eLinear;
        samplerInfo.minFilter = vk::Filter::eLinear;
        samplerInfo.mipmapMode = vk::SamplerMipmapMode::eLinear;
        samplerInfo.addressModeU = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeV = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeW = vk::SamplerAddressMode::eRepeat;
        samplerInfo.mipLodBias = 0.0f;
        samplerInfo.maxAnisotropy = 1.0f;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = 1.0f;
        defaultTexture.sampler = device.getLogicalDevice().createSampler(samplerInfo);

        defaultTextureCreated = true;
    }
    
    void MaterialTextureCache::unloadTexture(const std::string& path)
    {
        if (path.empty()) return;

        auto it = textureCache.find(path);
        if (it == textureCache.end()) return;

        // ~Texture waits for the device, so no frame uses the sets any more when they are freed.
        textureCache.erase(it);
        freeMaterialDescriptorSets();
        vfLogInfo("MaterialTextureCache: Unloaded texture '{}'", path);
    }

    bool MaterialTextureCache::usesTexture(const std::string& path) const
    {
        return std::any_of(textureCache.begin(), textureCache.end(),
                   [&path](const auto& entry) { return asset::isSameAsset(entry.first, path); }) ||
            std::any_of(failedPaths.begin(), failedPaths.end(),
                   [&path](const std::string& failed) { return asset::isSameAsset(failed, path); });
    }

    std::vector<std::string> MaterialTextureCache::keysOf(const std::string& path) const
    {
        std::vector<std::string> keys;
        for (const auto& [key, texture] : textureCache)
        {
            if (texture && asset::isSameAsset(key, path)) keys.push_back(key);
        }
        return keys;
    }

    bool MaterialTextureCache::reloadTexture(core::TextureReloadSource& source)
    {
        std::vector<std::unique_ptr<core::Texture>> replaced;
        for (auto& [path, texture] : textureCache)
        {
            if (!texture || !source.matches(path)) continue;
            if (auto fresh = source.create(texture->getRequestedFormat()))
            {
                replaced.push_back(std::exchange(texture, std::move(fresh)));
            }
        }
        const auto retried = std::erase_if(failedPaths, [&source](const std::string& path) { return source.matches(path); });
        if (replaced.empty() && retried == 0) return false;

        freeMaterialDescriptorSets();
        return true;
    }

    bool MaterialTextureCache::loadTexture(const std::string& path, vk::Format format)
    {
        if (path.empty()) return false;
        if (textureCache.contains(path)) return true;

        if (!defaultTextureCreated)
        {
            createDefaultTexture();
        }

        auto texture = std::make_unique<core::Texture>(device);
        try
        {
            texture->loadTextureFromFile(path, format, false);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Failed to load texture '{}': {}", path, e.what());
            failedPaths.insert(path);
            return false;
        }

        if (!texture->getImageView())
        {
            vfLogWarning("Failed to load texture '{}': image view is null after load", path);
            failedPaths.insert(path);
            return false;
        }
        failedPaths.erase(path);

        const auto& imgData = texture->getImageData();
        vfLogInfo("Loaded material texture: {} ({}x{}, {} mip levels)", path,
                   imgData.width, imgData.height, imgData.mipLevels);

        textureCache[path] = std::move(texture);
        return true;
    }
}
