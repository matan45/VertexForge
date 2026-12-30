#include "MaterialTextureCache.hpp"
#include "../../core/Device.hpp"
#include "../../core/Texture.hpp"
#include "../../core/TextureFileMatch.hpp"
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
#include <chrono>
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

        if (descriptorPools.empty())
        {
            addDescriptorPool();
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

    void MaterialTextureCache::addDescriptorPool()
    {
        vk::DescriptorPoolSize poolSize{};
        poolSize.type = vk::DescriptorType::eCombinedImageSampler;
        poolSize.descriptorCount = MaterialSetPool::CAPACITY * material::MAX_MATERIAL_TEXTURES;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        poolInfo.maxSets = MaterialSetPool::CAPACITY;

        descriptorPools.push_back({device.getLogicalDevice().createDescriptorPool(poolInfo)});
    }

    void MaterialTextureCache::destroyDescriptorPools()
    {
        for (const MaterialSetPool& entry : descriptorPools)
        {
            device.getLogicalDevice().destroyDescriptorPool(entry.pool);
        }
        descriptorPools.clear();
        materialDescriptorSets.clear();
    }

    MaterialTextureCache::MaterialDescriptorSet MaterialTextureCache::allocateDescriptorSet()
    {
        if (descriptorPools.empty() || !descriptorSetLayout)
        {
            vfLogError("Cannot allocate descriptor set: pool or layout not initialized");
            return {};
        }

        const size_t pool = poolWithRoom(descriptorPools);
        if (pool == descriptorPools.size()) addDescriptorPool();

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPools[pool].pool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        const vk::DescriptorSet set = device.getLogicalDevice().allocateDescriptorSets(allocInfo)[0];
        ++descriptorPools[pool].setsInUse;
        return {set, pool};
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

        for (int i = 0; i < material::MAX_MATERIAL_TEXTURES; ++i)
        {
            const core::TextureKey key(textures.getPath(i), isColourSlot(i));
            imageInfos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            imageInfos[i].imageView = getView(key);
            imageInfos[i].sampler = getSampler(key);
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
        if (descriptorPools.empty())
        {
            vfLogWarning("Descriptor pool not initialized, cannot create material descriptor set");
            return nullptr;
        }

        // Check cache first
        auto it = materialDescriptorSets.find(materialPath);
        if (it != materialDescriptorSets.end())
        {
            return it->second.set;
        }
        
        for (int i = 0; i < material::MAX_MATERIAL_TEXTURES; ++i)
        {
            const std::string& path = textures.getPath(i);
            if (!path.empty()) loadTexture(core::TextureKey(path, isColourSlot(i)));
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

        const MaterialDescriptorSet allocated = allocateDescriptorSet();
        if (!allocated.set)
        {
            vfLogError("Failed to allocate descriptor set for material: {}", materialPath);
            return nullptr;
        }

        updateMaterialDescriptorSet(allocated.set, textures);
        materialDescriptorSets[materialPath] = allocated;

        return allocated.set;
    }

    void MaterialTextureCache::invalidateMaterialDescriptorSet(const std::string& materialPath)
    {
        auto it = materialDescriptorSets.find(materialPath);
        if (it != materialDescriptorSets.end())
        {
            MaterialSetPool& owner = descriptorPools[it->second.pool];
            device.getLogicalDevice().waitIdle(); // the frames in flight may still draw with the set
            device.getLogicalDevice().freeDescriptorSets(owner.pool, it->second.set);
            --owner.setsInUse;
            materialDescriptorSets.erase(it);
            vfLogInfo("Invalidated descriptor set for material: {}", materialPath);
        }
    }

    void MaterialTextureCache::freeMaterialDescriptorSets()
    {
        for (MaterialSetPool& entry : descriptorPools)
        {
            device.getLogicalDevice().resetDescriptorPool(entry.pool);
            entry.setsInUse = 0;
        }
        materialDescriptorSets.clear();
    }

    void MaterialTextureCache::resetDescriptorResources()
    {
        destroyDescriptorPools(); // initDescriptorResources creates the first one again
        descriptorSetLayout = nullptr;
        vfLogInfo("Reset MaterialTextureCache descriptor resources");
    }

    vk::ImageView MaterialTextureCache::getView(const core::TextureKey& key) const
    {
        const auto it = textureCache.find(key);
        return it != textureCache.end() ? it->second.texture->getImageView() : defaultTexture.view;
    }

    vk::Sampler MaterialTextureCache::getSampler(const core::TextureKey& key) const
    {
        const auto it = textureCache.find(key);
        return it != textureCache.end() ? it->second.texture->getSampler() : defaultTexture.sampler;
    }

    void MaterialTextureCache::cleanUp()
    {
        destroyDescriptorPools();

        // Texture objects clean themselves up via destructor
        textureCache.clear();
        failedTextures.clear();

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

    void MaterialTextureCache::releaseMaterials()
    {
        freeMaterialDescriptorSets();
        textureCache.clear();
        failedTextures.clear();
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
    
    void MaterialTextureCache::unloadTexture(const core::TextureKey& key)
    {
        failedTextures.forget(key);
        auto it = textureCache.find(key);
        if (it == textureCache.end()) return;

        // ~Texture waits for the device, so no frame uses the sets any more when they are freed.
        textureCache.erase(it);
        freeMaterialDescriptorSets();
        vfLogInfo("MaterialTextureCache: Unloaded texture '{}'", key.path());
    }

    bool MaterialTextureCache::usesTexture(const std::string& path) const
    {
        const auto isSame = [&path](const core::TextureKey& key) { return asset::isSameAsset(key.path(), path); };
        return std::any_of(textureCache.begin(), textureCache.end(),
                   [&isSame](const auto& entry) { return isSame(entry.first); }) || failedTextures.any(isSame);
    }

    std::vector<core::TextureKey> MaterialTextureCache::keysOf(const core::TextureFileMatch& file) const
    {
        std::vector<core::TextureKey> keys;
        for (const auto& [key, cached] : textureCache)
        {
            if (file.matches(key, cached.guid)) keys.push_back(key);
        }
        return keys;
    }

    bool MaterialTextureCache::reloadTexture(core::TextureReloadSource& source)
    {
        std::vector<std::unique_ptr<core::Texture>> replaced;
        for (auto& [key, cached] : textureCache)
        {
            if (!source.matches(key.path())) continue;
            cached.guid = core::TextureFileMatch::guidOf(key.path());
            if (auto fresh = source.create(cached.texture->getRequestedFormat()))
            {
                replaced.push_back(std::exchange(cached.texture, std::move(fresh)));
            }
        }
        const size_t retried = failedTextures.forgetIf(
            [&source](const core::TextureKey& key) { return source.matches(key.path()); });
        if (replaced.empty() && retried == 0) return false;

        freeMaterialDescriptorSets();
        return true;
    }

    bool MaterialTextureCache::loadTexture(const core::TextureKey& key)
    {
        const std::string path = key.path();
        if (path.empty()) return false;
        if (textureCache.contains(key)) return true;

        const auto now = std::chrono::steady_clock::now();
        if (failedTextures.blocked(key, now)) return false;

        if (!defaultTextureCreated)
        {
            createDefaultTexture();
        }

        auto texture = std::make_unique<core::Texture>(device);
        try
        {
            texture->loadTextureFromFile(path, key.format(), false);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Failed to load texture '{}': {}", path, e.what());
            failedTextures.failed(key, now);
            return false;
        }

        if (!texture->getImageView())
        {
            vfLogWarning("Failed to load texture '{}': image view is null after load", path);
            failedTextures.failed(key, now);
            return false;
        }
        failedTextures.forget(key);

        const auto& imgData = texture->getImageData();
        vfLogInfo("Loaded material texture: {} ({}x{}, {} mip levels)", path,
                   imgData.width, imgData.height, imgData.mipLevels);

        textureCache.emplace(key, CachedTexture{std::move(texture), core::TextureFileMatch::guidOf(path)});
        return true;
    }
}
