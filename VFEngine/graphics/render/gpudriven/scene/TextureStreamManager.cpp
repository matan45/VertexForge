#include "TextureStreamManager.hpp"
#include "BindlessTextureManager.hpp"
#include "TextureMipCheck.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/TextureFormat.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../../core/ImageUtilities.hpp"
#include "../../../core/DeferredDeletionQueue.hpp"
#include "../../virtualtexture/svt/SVTTailMip.hpp" // VK-1480: svtTailStartMip
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <cmath>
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

        constexpr size_t initialStagingSize = 32 * 1024 * 1024;
        createStagingBuffer(std::max(initialStagingSize, config.maxBytesPerFrame));

        vfLogInfo("TextureStreamManager: Initialized (VRAM budget: {} MB, max {}/frame)",
                  config.vramBudgetBytes / (1024 * 1024), config.maxBytesPerFrame / (1024 * 1024));
    }

    void TextureStreamManager::cleanup()
    {
        if (!commandPool && textures.empty() && !stagingBuffer) return;

        vk::Device vkDevice = device.getLogicalDevice();
        if (!vkDevice) return;
        vkDevice.waitIdle();

        for (auto& future : pendingReads)
        {
            if (future.valid()) future.wait();
        }
        pendingReads.clear();
        uploadQueue.clear();
        inFlightReads.clear();

        for (auto& [path, tex] : textures)
        {
            if (tex.currentSampler) vkDevice.destroySampler(tex.currentSampler);
            if (tex.view) vkDevice.destroyImageView(tex.view);
            if (tex.image) vkDevice.destroyImage(tex.image);
            if (tex.allocation) { device.getMemoryManager().free(tex.allocation); tex.allocation = {}; }
        }
        textures.clear();
        streamHandles.clear();

        if (stagingBuffer)
        {
            vkDevice.destroyBuffer(stagingBuffer);
            stagingBuffer = nullptr;
            device.getMemoryManager().free(stagingAllocation);
            stagingAllocation = {};
            stagingMapped = nullptr;
        }

        if (commandPool)
        {
            vkDevice.destroyCommandPool(commandPool);
            commandPool = nullptr;
        }

        currentVRAMUsage = 0;
    }

    void TextureStreamManager::createStagingBuffer(size_t size)
    {
        if (stagingBuffer)
        {
            device.getLogicalDevice().destroyBuffer(stagingBuffer);
            device.getMemoryManager().free(stagingAllocation);
            stagingAllocation = {};
        }

        stagingBufferSize = size;

        core::BufferInfoRequest bufInfo(device.getLogicalDevice(), device.getPhysicalDevice());
        bufInfo.size = static_cast<vk::DeviceSize>(size);
        bufInfo.usage = vk::BufferUsageFlagBits::eTransferSrc;
        bufInfo.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                             vk::MemoryPropertyFlagBits::eHostCoherent;

        core::BufferUtilities::createBuffer(bufInfo, stagingBuffer, stagingAllocation, device.getMemoryManager());

        stagingMapped = stagingAllocation.mappedPtr;
    }

    uint32_t TextureStreamManager::registerTexture(const std::string& path, vk::Format format,
                                                   TextureResidency residency)
    {
        auto it = textures.find(path);
        if (it != textures.end())
        {
            // Finding #12: honor a higher residency request on a cache hit. A texture first registered
            // TailOnly (as an SVT tail) that a later caller needs Full — e.g. vegetation/billboards that
            // sample the bindless slot directly, with no SVT resolver — must be promoted, or it stays
            // permanently at the 128px tail. promoteToFull rebuilds on the SAME bindless slot.
            if (residency == TextureResidency::Full && it->second.tailOnly)
                promoteToFull(path);
            return it->second.bindlessIndex;
        }

        auto handle = resource::TextureStreamResource::openStream(path);
        if (!handle)
        {
            vfLogWarning("TextureStreamManager: Failed to open stream for '{}'", path);
            return INVALID_TEXTURE_INDEX;
        }

        StreamableTexture tex;
        tex.path = path;
        tex.requestedFormat = format;
        if (!createResidentImage(tex, *handle, residency))
            return INVALID_TEXTURE_INDEX;

        tex.bindlessIndex = bindlessTextures.registerTexture(path, tex.view, tex.currentSampler);
        if (tex.bindlessIndex == INVALID_TEXTURE_INDEX)
        {
            retireImage(tex);
            return INVALID_TEXTURE_INDEX;
        }

        streamHandles[path] = std::move(handle);
        textures[path] = std::move(tex);

        return textures[path].bindlessIndex;
    }

    bool TextureStreamManager::createResidentImage(StreamableTexture& tex, resource::TextureStreamHandle& handle,
                                                   TextureResidency residency)
    {
        const auto& header = handle.getHeader();
        tex.format = core::resolveTextureFormat(header.compression, tex.requestedFormat);
        tex.tailOnly = residency == TextureResidency::TailOnly;

        // VK-1480: TailOnly keeps only the coarse tail (base <= 128px) as a tiny permanent SVT fallback.
        const uint32_t firstMip = tex.tailOnly ? svtTailStartMip(header.width, header.height, header.mipLevels)
                                               : residentTailStart(header.mipLevels, config.tailMipCount);

        std::vector<resource::MipLevelData> mips;
        bool usable = handle.readMipRange(firstMip, header.mipLevels - 1, mips) && !mips.empty();
        for (uint32_t i = 0; usable && i < static_cast<uint32_t>(mips.size()); ++i)
            usable = isMipOfHeader(header, firstMip + i, mips[i]);
        if (!usable)
        {
            vfLogWarning("TextureStreamManager: Failed to read the resident mips of '{}'", tex.path);
            return false;
        }

        if (tex.tailOnly)
        {
            tex.width = mips.front().width;   // tail base dims (source mip firstMip)
            tex.height = mips.front().height;
            tex.totalMipLevels = static_cast<uint32_t>(mips.size()); // levels in the created image
            tex.lowestLoadedMip = 0;          // fully resident (all retained mips uploaded)
        }
        else
        {
            tex.width = header.width;
            tex.height = header.height;
            tex.totalMipLevels = header.mipLevels;
            tex.lowestLoadedMip = firstMip;
        }

        const bool created = tex.tailOnly ? createTailOnlyImage(tex, firstMip, mips)
                                          : createStreamableImage(tex, header, mips);
        if (!created)
            vfLogWarning("TextureStreamManager: Failed to create the image of '{}'", tex.path);
        return created;
    }

    void TextureStreamManager::retireImage(StreamableTexture& tex)
    {
        currentVRAMUsage = (tex.gpuMemoryUsage <= currentVRAMUsage)
                               ? currentVRAMUsage - tex.gpuMemoryUsage
                               : 0;
        tex.gpuMemoryUsage = 0;

        // The image may still be referenced by frames in flight — defer destruction
        if (deletionQueue)
        {
            if (tex.currentSampler) deletionQueue->queueSampler(tex.currentSampler);
            if (tex.image)
            {
                std::vector<vk::ImageView> views;
                if (tex.view) views.push_back(tex.view);
                deletionQueue->queueImage(tex.image, tex.allocation, device.getMemoryManager(), views);
            }
        }
        else
        {
            vk::Device vkDevice = device.getLogicalDevice();
            vkDevice.waitIdle();
            if (tex.currentSampler) vkDevice.destroySampler(tex.currentSampler);
            if (tex.view) vkDevice.destroyImageView(tex.view);
            if (tex.image) vkDevice.destroyImage(tex.image);
            if (tex.allocation) device.getMemoryManager().free(tex.allocation);
        }

        tex.currentSampler = nullptr;
        tex.view = nullptr;
        tex.image = nullptr;
        tex.allocation = {};
    }

    void TextureStreamManager::replaceImage(StreamableTexture& current, StreamableTexture&& fresh)
    {
        fresh.bindlessIndex = current.bindlessIndex;
        fresh.distanceToCamera = current.distanceToCamera;
        fresh.lastAccessFrame = current.lastAccessFrame;

        // The slot stays, so everything that holds its index (materials, terrain layers, SVT fallbacks) stays valid.
        bindlessTextures.updateDescriptor(fresh.bindlessIndex, fresh.view, fresh.currentSampler);
        retireImage(current);
        current = std::move(fresh);
    }

    void TextureStreamManager::drainReads(const std::string& path)
    {
        // In-flight async reads capture the raw stream handle pointer; wait them
        // out before the handle is destroyed.
        bool hasInFlightRead = std::any_of(inFlightReads.begin(), inFlightReads.end(),
            [&path](const auto& key) { return key.first == path; });
        if (hasInFlightRead)
        {
            for (auto& future : pendingReads)
            {
                if (future.valid()) future.wait();
            }
            processCompletedReads();
        }

        // Drop completed reads queued for upload
        {
            std::lock_guard lock(uploadQueueMutex);
            std::erase_if(uploadQueue, [&path](const TextureMipReadResult& r) { return r.path == path; });
        }
    }

    bool TextureStreamManager::unregisterTexture(const std::string& path)
    {
        auto it = textures.find(path);
        if (it == textures.end())
            return false;

        drainReads(path);
        bindlessTextures.unregisterTexture(path);
        retireImage(it->second);

        textures.erase(it);
        streamHandles.erase(path);

        vfLogDebug("TextureStreamManager: Unregistered texture '{}'", path);
        return true;
    }

    bool TextureStreamManager::reloadTexture(const std::string& path)
    {
        auto it = textures.find(path);
        if (it == textures.end())
            return false;

        drainReads(path);

        StreamableTexture& current = it->second;
        StreamableTexture fresh;
        fresh.path = path;
        fresh.requestedFormat = current.requestedFormat;

        bool created = false;
        auto handle = resource::TextureStreamResource::openStream(path);
        try
        {
            created = handle && createResidentImage(fresh, *handle, current.tailOnly ? TextureResidency::TailOnly
                                                                                     : TextureResidency::Full);
        }
        catch (const std::exception& e)
        {
            vfLogError("TextureStreamManager: Reloading '{}' failed: {}", path, e.what());
        }

        if (!created)
        {
            retireImage(fresh);
            // The old image stays at the mips it has. The old handle's offsets no longer fit the file, so without a
            // handle nothing more streams in until the next reimport.
            streamHandles.erase(path);
            vfLogWarning("TextureStreamManager: '{}' keeps its old image", path);
            return false;
        }

        replaceImage(current, std::move(fresh));
        streamHandles[path] = std::move(handle);
        vfLogDebug("TextureStreamManager: Reloaded texture '{}'", path);
        return true;
    }

    bool TextureStreamManager::promoteToFull(const std::string& path)
    {
        auto it = textures.find(path);
        if (it == textures.end())
            return false;
        if (!it->second.tailOnly)
            return true; // already a full streamed image

        auto handleIt = streamHandles.find(path);
        if (handleIt == streamHandles.end())
        {
            // A reload that could not read the new file dropped the handle. The file may be readable by now.
            auto reopened = resource::TextureStreamResource::openStream(path);
            if (!reopened)
                return false;
            handleIt = streamHandles.emplace(path, std::move(reopened)).first;
        }

        // Build a full-mip streamed image that reuses the SAME bindless slot (no new registration).
        StreamableTexture full;
        full.path = path;
        full.requestedFormat = it->second.requestedFormat;
        if (!createResidentImage(full, *handleIt->second, TextureResidency::Full))
        {
            streamHandles.erase(handleIt); // the next try opens the file again
            return false;
        }

        replaceImage(it->second, std::move(full));
        vfLogDebug("TextureStreamManager: promoted tail-only '{}' to full", path);
        return true;
    }

    vk::Sampler TextureStreamManager::createMipClampedSampler(uint32_t minLod, uint32_t maxLod)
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
        samplerInfo.minLod = static_cast<float>(minLod);
        samplerInfo.maxLod = static_cast<float>(maxLod);

        return device.getLogicalDevice().createSampler(samplerInfo);
    }

    void TextureStreamManager::updateSamplerAndDescriptor(StreamableTexture& tex)
    {
        vk::Sampler oldSampler = tex.currentSampler;
        tex.currentSampler = createMipClampedSampler(tex.lowestLoadedMip, tex.totalMipLevels - 1);
        bindlessTextures.updateDescriptor(tex.bindlessIndex, tex.view, tex.currentSampler);

        if (deletionQueue && oldSampler)
            deletionQueue->queueSampler(oldSampler);
        else if (oldSampler)
            device.getLogicalDevice().destroySampler(oldSampler);
    }

    uint32_t TextureStreamManager::getTextureIndex(const std::string& path) const
    {
        auto it = textures.find(path);
        if (it != textures.end())
            return it->second.bindlessIndex;
        return INVALID_TEXTURE_INDEX;
    }

    bool TextureStreamManager::isRegistered(const std::string& path) const
    {
        return textures.contains(path);
    }

    std::vector<std::string> TextureStreamManager::keysOf(const std::string& path) const
    {
        std::vector<std::string> keys;
        for (const auto& [key, tex] : textures)
        {
            if (asset::isSameAsset(key, path)) keys.push_back(key);
        }
        return keys;
    }

    void TextureStreamManager::resetDistances()
    {
        for (auto& [path, tex] : textures)
            tex.distanceToCamera = std::numeric_limits<float>::max();
    }

    void TextureStreamManager::updateTextureDistance(const std::string& path, float distance)
    {
        auto it = textures.find(path);
        if (it != textures.end())
            it->second.distanceToCamera = std::min(it->second.distanceToCamera, distance);
    }

    uint32_t TextureStreamManager::calculateDesiredMip(float distance, uint32_t totalMips) const
    {
        if (distance <= 0.0f || totalMips <= 1) return 0;

        constexpr float texelDensityFactor = 0.01f;
        float desiredMipFloat = std::floor(std::log2(distance * texelDensityFactor + 1.0f));
        uint32_t desiredMip = static_cast<uint32_t>(std::max(0.0f, desiredMipFloat));

        return std::min(desiredMip, totalMips - 1);
    }

    float TextureStreamManager::calculatePriority(uint32_t currentMip, uint32_t desiredMip, float distance) const
    {
        float qualityGap = static_cast<float>(currentMip - desiredMip);
        return qualityGap * 10.0f + 1.0f / (distance + 1.0f);
    }

    size_t TextureStreamManager::estimateMipVRAM(uint32_t width, uint32_t height, uint32_t mipLevel,
                                                  vk::Format format) const
    {
        uint32_t mipW = std::max(1u, width >> mipLevel);
        uint32_t mipH = std::max(1u, height >> mipLevel);

        if (format == vk::Format::eBc7UnormBlock || format == vk::Format::eBc7SrgbBlock)
        {
            uint32_t blocksW = (mipW + 3) / 4;
            uint32_t blocksH = (mipH + 3) / 4;
            return blocksW * blocksH * 16;
        }

        return mipW * mipH * 4;
    }

    size_t TextureStreamManager::estimateFullImageVRAM(uint32_t width, uint32_t height,
                                                        uint32_t mipLevels, vk::Format format) const
    {
        size_t total = 0;
        for (uint32_t i = 0; i < mipLevels; ++i)
            total += estimateMipVRAM(width, height, i, format);
        return total;
    }

    void TextureStreamManager::clear()
    {
        cleanup();
    }

    void TextureStreamManager::appendVramRows(std::vector<memory::VramAssetRow>& out, uint64_t& texTotal) const
    {
        out.reserve(out.size() + textures.size());
        for (const auto& [path, tex] : textures)
        {
            out.push_back(memory::VramAssetRow{path, memory::VramAssetCategory::Texture,
                                               static_cast<uint64_t>(tex.gpuMemoryUsage)});
        }
        // Authoritative running total (mirrors currentVRAMUsage) — the exact field
        // CullingStatsCollector reads as textureStream.vramUsedBytes.
        texTotal = static_cast<uint64_t>(stats.vramUsedBytes);
    }
}
