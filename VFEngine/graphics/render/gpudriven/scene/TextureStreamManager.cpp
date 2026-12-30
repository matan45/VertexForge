#include "TextureStreamManager.hpp"
#include "BindlessTextureManager.hpp"
#include "TextureResidencyPlan.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/TextureFileMatch.hpp"
#include "../../../core/TextureFormat.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../../core/DeferredDeletionQueue.hpp"
#include "../../virtualtexture/svt/SVTTailMip.hpp"
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

namespace render::gpudriven
{
    TextureStreamManager::TextureStreamManager(core::Device& device, BindlessTextureManager& bindlessMgr)
        : device(device), bindlessTextures(bindlessMgr)
    {
    }

    TextureStreamManager::~TextureStreamManager()
    {
        cleanup();
    }

    void TextureStreamManager::init()
    {
        vk::CommandPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
                         vk::CommandPoolCreateFlagBits::eTransient;
        poolInfo.queueFamilyIndex = device.getQueueFamilyIndices().graphicsAndComputeFamily.value();
        commandPool = device.getLogicalDevice().createCommandPool(poolInfo);

        createSampler();

        constexpr uint64_t initialStagingSize = 32 * 1024 * 1024;
        createStagingBuffer(static_cast<size_t>(std::max(initialStagingSize, config.maxBytesPerFrame)));

        vfLogInfo("TextureStreamManager: Initialized (VRAM budget: {} MB, max {}/frame)",
                  config.vramBudgetBytes / (1024 * 1024), config.maxBytesPerFrame / (1024 * 1024));
    }

    void TextureStreamManager::cleanup()
    {
        if (!commandPool && textures.empty() && !stagingBuffer) return;

        vk::Device vkDevice = device.getLogicalDevice();
        if (!vkDevice) return;
        vkDevice.waitIdle();

        for (const PendingRead& read : pendingReads)
        {
            if (read.mips.valid()) read.mips.wait();
        }
        pendingReads.clear();
        completedReads.clear();
        retries.clear();
        failedImages.clear();

        releasedImages.releaseAll([this](StreamImage& image) { destroyImage(image); });
        for (auto& [key, texture] : textures) destroyImage(texture.gpu);
        textures.clear();

        if (sampler)
        {
            vkDevice.destroySampler(sampler);
            sampler = nullptr;
        }

        if (stagingBuffer)
        {
            vkDevice.destroyBuffer(stagingBuffer);
            stagingBuffer = nullptr;
            device.getMemoryManager().free(stagingAllocation);
            stagingAllocation = {};
            stagingMapped = nullptr;
            stagingBufferSize = 0;
        }

        if (commandPool)
        {
            vkDevice.destroyCommandPool(commandPool);
            commandPool = nullptr;
        }
    }

    void TextureStreamManager::createStagingBuffer(size_t size)
    {
        if (stagingBuffer)
        {
            device.getLogicalDevice().destroyBuffer(stagingBuffer);
            stagingBuffer = nullptr;
            device.getMemoryManager().free(stagingAllocation);
            stagingAllocation = {};
            stagingMapped = nullptr;
            stagingBufferSize = 0;
        }

        core::BufferInfoRequest bufInfo(device.getLogicalDevice(), device.getPhysicalDevice());
        bufInfo.size = static_cast<vk::DeviceSize>(size);
        bufInfo.usage = vk::BufferUsageFlagBits::eTransferSrc;
        bufInfo.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                             vk::MemoryPropertyFlagBits::eHostCoherent;

        core::BufferUtilities::createBuffer(bufInfo, stagingBuffer, stagingAllocation, device.getMemoryManager());

        stagingMapped = stagingAllocation.mappedPtr;
        stagingBufferSize = size;
    }

    void TextureStreamManager::createSampler()
    {
        vk::SamplerCreateInfo samplerInfo{};
        samplerInfo.magFilter = vk::Filter::eLinear;
        samplerInfo.minFilter = vk::Filter::eLinear;
        samplerInfo.mipmapMode = vk::SamplerMipmapMode::eLinear;
        samplerInfo.addressModeU = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeV = vk::SamplerAddressMode::eRepeat;
        samplerInfo.addressModeW = vk::SamplerAddressMode::eRepeat;
        samplerInfo.mipLodBias = 0.0f;
        samplerInfo.anisotropyEnable = VK_TRUE;
        samplerInfo.maxAnisotropy = device.getPhysicalDevice().getProperties().limits.maxSamplerAnisotropy;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = VK_LOD_CLAMP_NONE;

        sampler = device.getLogicalDevice().createSampler(samplerInfo);
    }

    uint32_t TextureStreamManager::registerTexture(const core::TextureKey& key, TextureResidency residency)
    {
        const TimePoint now = std::chrono::steady_clock::now();
        if (const auto it = textures.find(key); it != textures.end())
        {
            StreamableTexture& texture = it->second;
            if (residency != TextureResidency::TailOnly) texture.tailOnly = false;
            if (residency == TextureResidency::Pinned && !texture.pinned)
            {
                texture.pinned = true;
                // When it fails, update() reads the mips once the retry is due.
                if (!loadAllMips(key, texture)) retries.failed(key, now);
            }
            return texture.bindlessIndex;
        }

        if (retries.blocked(key, now)) return INVALID_TEXTURE_INDEX;

        constexpr uint32_t floorOnly = std::numeric_limits<uint32_t>::max();
        StreamableTexture texture;
        if (!loadTexture(key, residency == TextureResidency::Pinned ? 0 : floorOnly, texture))
        {
            retries.failed(key, now);
            vfLogWarning("TextureStreamManager: '{}' could not be loaded", key.path());
            return INVALID_TEXTURE_INDEX;
        }

        texture.bindlessIndex = bindlessTextures.registerTexture(key.text(), texture.gpu.view, sampler);
        if (texture.bindlessIndex == INVALID_TEXTURE_INDEX)
        {
            retireImage(texture.gpu);
            retries.failed(key, now);
            return INVALID_TEXTURE_INDEX;
        }

        texture.tailOnly = residency == TextureResidency::TailOnly;
        texture.pinned = residency == TextureResidency::Pinned;
        texture.lastUsedUpdate = updateCount;
        retries.forget(key);
        return textures.emplace(key, std::move(texture)).first->second.bindlessIndex;
    }

    bool TextureStreamManager::releaseTexture(const core::TextureKey& key)
    {
        retries.forget(key);
        failedImages.forget(key);
        const auto it = textures.find(key);
        if (it == textures.end()) return false;

        // A read in flight owns the file handle, and its result will find no texture.
        bindlessTextures.releaseTexture(key.text());
        releasedImages.hold(it->second.gpu);
        textures.erase(it);
        return true;
    }

    bool TextureStreamManager::reloadTexture(const core::TextureKey& key)
    {
        const auto it = textures.find(key);
        if (it == textures.end()) return false;
        StreamableTexture& current = it->second;

        StreamableTexture fresh;
        if (!loadTexture(key, current.pinned ? 0 : std::numeric_limits<uint32_t>::max(), fresh))
        {
            // The old image stays. The old handle's offsets no longer fit the file, so no read may use it.
            current.handle.reset();
            current.serial = ++lastSerial;
            current.reading = false;
            retries.failed(key, std::chrono::steady_clock::now());
            vfLogWarning("TextureStreamManager: '{}' keeps its old image", key.path());
            return false;
        }

        fresh.bindlessIndex = current.bindlessIndex;
        fresh.tailOnly = current.tailOnly;
        fresh.pinned = current.pinned;
        fresh.nearestUse = current.nearestUse;
        fresh.lastUsedUpdate = current.lastUsedUpdate;

        // The slot stays, so everything that holds its index (materials, terrain layers, SVT fallbacks) stays valid. It
        // may be rewritten: loadTexture has just waited for the graphics queue.
        bindlessTextures.updateTexture(fresh.bindlessIndex, fresh.gpu.view, sampler);
        retireImage(current.gpu);
        current = std::move(fresh);
        retries.forget(key);
        failedImages.forget(key);
        return true;
    }

    bool TextureStreamManager::loadTexture(const core::TextureKey& key, uint32_t firstMip, StreamableTexture& out)
    {
        try
        {
            std::shared_ptr<resource::TextureStreamHandle> handle = resource::TextureStreamResource::openStream(key.path());
            if (!handle) return false;

            out.header = handle->getHeader();
            out.guid = core::TextureFileMatch::guidOf(key.path());
            out.format = core::resolveTextureFormat(out.header.compression, key.format());
            out.bytesFrom = mipBytesFrom(out.header);
            out.floorMip = svtTailStartMip(out.header.width, out.header.height, out.header.mipLevels);
            out.residentMip = out.header.mipLevels; // nothing yet
            out.serial = ++lastSerial;

            const uint32_t first = std::min(firstMip, out.floorMip);
            std::vector<ImageStep> steps(1);
            steps[0].key = &key;
            steps[0].texture = &out;
            steps[0].firstMip = first;
            if (!readMips(*handle, first, out.header.mipLevels - 1, steps[0].newMips)) return false;

            out.handle = std::move(handle);
            out.targetMip = first;
            return buildImages(steps);
        }
        catch (const std::exception& e)
        {
            // A broken size can ask for more memory than there is.
            vfLogError("TextureStreamManager: Loading '{}' failed: {}", key.path(), e.what());
            return false;
        }
    }

    bool TextureStreamManager::loadAllMips(const core::TextureKey& key, StreamableTexture& texture)
    {
        if (texture.residentMip == 0) return true;
        if (!texture.handle) return false;
        try
        {
            std::vector<ImageStep> steps(1);
            steps[0].key = &key;
            steps[0].texture = &texture;
            steps[0].firstMip = 0;
            return readMips(*texture.handle, 0, texture.residentMip - 1, steps[0].newMips) && buildImages(steps);
        }
        catch (const std::exception& e)
        {
            vfLogError("TextureStreamManager: Reading '{}' failed: {}", key.path(), e.what());
            return false;
        }
    }

    void TextureStreamManager::destroyImage(StreamImage& image)
    {
        vk::Device vkDevice = device.getLogicalDevice();
        if (image.view) vkDevice.destroyImageView(image.view);
        if (image.image) vkDevice.destroyImage(image.image);
        if (image.allocation) device.getMemoryManager().free(image.allocation);
        image = {};
    }

    void TextureStreamManager::retireImage(StreamImage& image)
    {
        if (!image.image) return;

        if (deletionQueue)
        {
            deletionQueue->queueImage(image.image, image.allocation, device.getMemoryManager(), {image.view});
            image = {};
            return;
        }
        device.getLogicalDevice().waitIdle();
        destroyImage(image);
    }

    void TextureStreamManager::unpinAll()
    {
        for (auto& [key, texture] : textures) texture.pinned = false;
    }

    void TextureStreamManager::reportUse(const core::TextureKey& key, float distance)
    {
        const auto it = textures.find(key);
        if (it != textures.end()) it->second.nearestUse = std::min(it->second.nearestUse, distance);
    }

    uint32_t TextureStreamManager::getTextureIndex(const core::TextureKey& key) const
    {
        const auto it = textures.find(key);
        return it != textures.end() ? it->second.bindlessIndex : INVALID_TEXTURE_INDEX;
    }

    bool TextureStreamManager::isRegistered(const core::TextureKey& key) const
    {
        return textures.contains(key);
    }

    bool TextureStreamManager::isPinned(const core::TextureKey& key) const
    {
        const auto it = textures.find(key);
        return it != textures.end() && it->second.pinned;
    }

    std::vector<core::TextureKey> TextureStreamManager::keysOf(const core::TextureFileMatch& file) const
    {
        std::vector<core::TextureKey> keys;
        for (const auto& [key, texture] : textures)
        {
            if (file.matches(key, texture.guid)) keys.push_back(key);
        }
        return keys;
    }

    bool TextureStreamManager::usesTexture(const std::string& path) const
    {
        const auto isSame = [&path](const core::TextureKey& key) { return asset::isSameAsset(key.path(), path); };
        return std::any_of(textures.begin(), textures.end(),
                           [&isSame](const auto& entry) { return isSame(entry.first); }) || retries.any(isSame);
    }

    void TextureStreamManager::forgetFailed(const std::string& path)
    {
        retries.forgetIf([&path](const core::TextureKey& key) { return asset::isSameAsset(key.path(), path); });
    }

    void TextureStreamManager::appendVramRows(std::vector<memory::VramAssetRow>& out, uint64_t& texTotal) const
    {
        // The memory tools compare rows by name, so a file has one row.
        std::unordered_map<std::string, uint64_t> bytesOfFile;
        for (const auto& [key, texture] : textures) bytesOfFile[key.path()] += texture.bytesFrom[texture.residentMip];

        out.reserve(out.size() + bytesOfFile.size());
        for (const auto& [path, bytes] : bytesOfFile)
            out.push_back(memory::VramAssetRow{path, memory::VramAssetCategory::Texture, bytes});

        texTotal = static_cast<uint64_t>(stats.vramUsedBytes);
    }
}
