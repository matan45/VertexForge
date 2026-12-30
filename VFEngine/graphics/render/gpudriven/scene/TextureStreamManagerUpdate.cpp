#include "TextureStreamManager.hpp"
#include "BindlessTextureManager.hpp"
#include "TextureMipCheck.hpp"
#include "TextureResidencyPlan.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/ImageUtilities.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <span>
#include <utility>

namespace render::gpudriven
{
    namespace
    {
        // Every reader of the bindless table samples in the fragment stage, the RVT bake too.
        constexpr vk::PipelineStageFlags SAMPLING_STAGES = vk::PipelineStageFlagBits::eFragmentShader;

        // A copy starts at a multiple of the texel block: 16 bytes in BC7, 4 in RGBA8.
        size_t stagingBytes(const resource::MipLevelData& mip) { return (static_cast<size_t>(mip.dataSize) + 15) & ~size_t{15}; }

        vk::ImageSubresourceLayers mipLayer(uint32_t level)
        {
            return vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, level, 0, 1);
        }
    }

    bool TextureStreamManager::readMips(resource::TextureStreamHandle& handle, uint32_t firstMip, uint32_t lastMip,
                                        std::vector<resource::MipLevelData>& mips)
    {
        if (!handle.readMipRange(firstMip, lastMip, mips)) return false;
        for (uint32_t i = 0; i < static_cast<uint32_t>(mips.size()); ++i)
        {
            if (!isMipOfHeader(handle.getHeader(), firstMip + i, mips[i])) return false;
        }
        return true;
    }

    StreamImage TextureStreamManager::createImage(const StreamableTexture& texture, uint32_t firstMip)
    {
        const vk::Device vkDevice = device.getLogicalDevice();
        const auto& base = texture.header.mipInfos[firstMip];
        const uint32_t levels = texture.header.mipLevels - firstMip;

        StreamImage image;
        core::ImageInfoRequest imageInfo(
            vkDevice, device.getPhysicalDevice(),
            base.width, base.height, 1, levels,
            texture.format, vk::ImageTiling::eOptimal,
            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                vk::ImageUsageFlagBits::eTransferSrc,
            vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        core::ImageUtilities::createImage(imageInfo, image.image, image.allocation, device.getMemoryManager());

        try
        {
            core::ImageViewInfoRequest viewInfo(
                vkDevice, image.image, texture.format,
                vk::ImageAspectFlagBits::eColor,
                vk::ImageViewType::e2D, 1, levels
            );
            core::ImageUtilities::createImageView(viewInfo, image.view);
        }
        catch (...)
        {
            destroyImage(image);
            throw;
        }
        return image;
    }

    void TextureStreamManager::recordStep(vk::CommandBuffer cmd, const ImageStep& step, vk::Image target,
                                          size_t& stagingOffset)
    {
        const StreamableTexture& texture = *step.texture;
        const uint32_t mipLevels = texture.header.mipLevels;

        vk::ImageMemoryBarrier barrier{};
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = target;
        barrier.subresourceRange = vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0,
                                                             mipLevels - step.firstMip, 0, 1);
        barrier.oldLayout = vk::ImageLayout::eUndefined;
        barrier.newLayout = vk::ImageLayout::eTransferDstOptimal;
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer,
                            {}, nullptr, nullptr, barrier);

        for (uint32_t level = 0; level < static_cast<uint32_t>(step.newMips.size()); ++level)
        {
            const resource::MipLevelData& mip = step.newMips[level];
            std::memcpy(static_cast<char*>(stagingMapped) + stagingOffset, mip.data.data(), mip.dataSize);

            vk::BufferImageCopy region{};
            region.bufferOffset = static_cast<vk::DeviceSize>(stagingOffset);
            region.imageSubresource = mipLayer(level);
            region.imageExtent = vk::Extent3D{mip.width, mip.height, 1};
            cmd.copyBufferToImage(stagingBuffer, target, vk::ImageLayout::eTransferDstOptimal, region);

            stagingOffset += stagingBytes(mip);
        }

        if (texture.gpu.image)
        {
            // It stays a copy source: from the end of this step on its slot shows the target.
            vk::ImageMemoryBarrier source = barrier;
            source.image = texture.gpu.image;
            source.subresourceRange.levelCount = mipLevels - texture.residentMip;
            source.oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            source.newLayout = vk::ImageLayout::eTransferSrcOptimal;
            source.srcAccessMask = vk::AccessFlagBits::eShaderRead;
            source.dstAccessMask = vk::AccessFlagBits::eTransferRead;
            cmd.pipelineBarrier(SAMPLING_STAGES, vk::PipelineStageFlagBits::eTransfer, {}, nullptr, nullptr, source);

            std::vector<vk::ImageCopy> kept;
            for (uint32_t mip = std::max(step.firstMip, texture.residentMip); mip < mipLevels; ++mip)
            {
                const auto& info = texture.header.mipInfos[mip];
                kept.push_back(vk::ImageCopy(mipLayer(mip - texture.residentMip), {}, mipLayer(mip - step.firstMip), {},
                                             vk::Extent3D{info.width, info.height, 1}));
            }
            cmd.copyImage(texture.gpu.image, vk::ImageLayout::eTransferSrcOptimal,
                          target, vk::ImageLayout::eTransferDstOptimal, kept);
        }

        barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
        barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, SAMPLING_STAGES, {}, nullptr, nullptr, barrier);
    }

    bool TextureStreamManager::buildImages(std::span<const ImageStep> steps)
    {
        if (steps.empty()) return true;

        const vk::Device vkDevice = device.getLogicalDevice();
        std::vector<StreamImage> images;
        vk::CommandBuffer cmd;
        try
        {
            size_t stagingSize = 0;
            images.reserve(steps.size());
            for (const ImageStep& step : steps)
            {
                images.push_back(createImage(*step.texture, step.firstMip));
                for (const resource::MipLevelData& mip : step.newMips) stagingSize += stagingBytes(mip);
            }
            // Nothing reads the old one: every earlier submit was waited for.
            if (stagingSize > stagingBufferSize) createStagingBuffer(stagingSize);

            vk::CommandBufferAllocateInfo allocInfo{};
            allocInfo.level = vk::CommandBufferLevel::ePrimary;
            allocInfo.commandPool = commandPool;
            allocInfo.commandBufferCount = 1;
            cmd = vkDevice.allocateCommandBuffers(allocInfo)[0];

            vk::CommandBufferBeginInfo beginInfo{};
            beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
            cmd.begin(beginInfo);
            size_t stagingOffset = 0;
            for (size_t i = 0; i < steps.size(); ++i) recordStep(cmd, steps[i], images[i].image, stagingOffset);
            cmd.end();

            vk::SubmitInfo submitInfo{};
            submitInfo.commandBufferCount = 1;
            submitInfo.pCommandBuffers = &cmd;
            device.submitGraphics(submitInfo);
            device.waitGraphicsIdle();
        }
        catch (const std::exception& e)
        {
            vfLogError("TextureStreamManager: Building {} image(s), '{}' first, failed: {}", steps.size(),
                       steps.front().key->path(), e.what());
            if (cmd) vkDevice.freeCommandBuffers(commandPool, cmd);
            for (StreamImage& image : images) destroyImage(image);
            return false;
        }
        vkDevice.freeCommandBuffers(commandPool, cmd);

        // No submitted frame reads a slot any more, so those in use may get their new image (VK-1926).
        for (size_t i = 0; i < steps.size(); ++i)
        {
            StreamableTexture& texture = *steps[i].texture;
            bindlessTextures.updateTexture(texture.bindlessIndex, images[i].view, sampler);
            retireImage(texture.gpu);
            texture.gpu = images[i];
            texture.residentMip = steps[i].firstMip;
        }
        return true;
    }

    bool TextureStreamManager::update()
    {
        const TimePoint now = std::chrono::steady_clock::now();
        ++updateCount;
        stats = {};
        stats.vramBudgetBytes = static_cast<size_t>(config.vramBudgetBytes);

        // The bindless table counted the same scene update, so their slots show the default texture already.
        releasedImages.onSceneUpdate([this](StreamImage& image) { retireImage(image); });

        collectReads(now);
        const bool pinnedReopened = reopenFiles(now);
        planMips();
        const bool pinnedGrew = applyPlan(now);
        startReads(now);
        updateStats();

        for (auto& [key, texture] : textures) texture.nearestUse = std::numeric_limits<float>::max();
        return pinnedReopened || pinnedGrew;
    }

    void TextureStreamManager::collectReads(TimePoint now)
    {
        for (auto read = pendingReads.begin(); read != pendingReads.end();)
        {
            if (read->mips.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                ++read;
                continue;
            }

            std::vector<resource::MipLevelData> mips = read->mips.get();
            const auto it = textures.find(read->key);
            if (it != textures.end() && it->second.serial == read->serial)
            {
                if (mips.empty())
                {
                    it->second.reading = false;
                    retries.failed(read->key, now);
                }
                else
                {
                    completedReads.push_back({read->key, read->serial, read->firstMip, std::move(mips)});
                }
            }
            read = pendingReads.erase(read);
        }
    }

    bool TextureStreamManager::reopenFiles(TimePoint now)
    {
        std::vector<core::TextureKey> due;
        for (const auto& [key, texture] : textures)
        {
            if (!texture.handle && !retries.blocked(key, now)) due.push_back(key);
        }

        bool pinnedChanged = false;
        for (const core::TextureKey& key : due)
        {
            if (reloadTexture(key) && isPinned(key)) pinnedChanged = true;
        }
        return pinnedChanged;
    }

    void TextureStreamManager::planMips()
    {
        std::vector<ResidencyRequest> requests;
        std::vector<StreamableTexture*> planned;
        requests.reserve(textures.size());
        planned.reserve(textures.size());

        for (auto& [key, texture] : textures)
        {
            ResidencyRequest request;
            if (texture.pinned)
            {
                request.kind = ResidencyRequest::Kind::Fixed;
                request.desiredMip = 0;
            }
            else if (texture.tailOnly)
            {
                request.kind = ResidencyRequest::Kind::Fixed;
                request.desiredMip = texture.floorMip;
            }
            else if (texture.nearestUse < std::numeric_limits<float>::max())
            {
                request.kind = ResidencyRequest::Kind::Used;
                request.desiredMip = desiredMip(texture.nearestUse, texture.header.mipLevels);
                texture.lastUsedUpdate = updateCount;
            }
            request.bytesFrom = texture.bytesFrom.data();
            request.floorMip = texture.floorMip;
            request.residentMip = texture.residentMip;
            request.lastUsedUpdate = texture.lastUsedUpdate;
            request.serial = texture.serial;
            requests.push_back(request);
            planned.push_back(&texture);
        }

        const uint64_t pinnedBytes = fixedBytes(requests);
        const bool overHalf = pinnedBytes > config.vramBudgetBytes / 2;
        if (overHalf && !pinnedOverHalf)
        {
            constexpr uint64_t MIB = 1024 * 1024;
            vfLogWarning("TextureStreamManager: Terrain layers and SVT fallbacks take {} MB, more than half of the {} MB for "
                         "textures. All others share {} MB, so they may look blurred.", pinnedBytes / MIB,
                         config.vramBudgetBytes / MIB, config.vramBudgetBytes / 2 / MIB);
        }
        pinnedOverHalf = overHalf;

        const std::vector<uint32_t> targets = planResidency(requests, config.vramBudgetBytes);
        for (size_t i = 0; i < planned.size(); ++i) planned[i]->targetMip = targets[i];
    }

    bool TextureStreamManager::applyPlan(TimePoint now)
    {
        std::vector<ImageStep> steps;

        // What gets smaller comes first: it pays for the rest. It needs no file, so a failed read does not stop it.
        for (auto& [key, texture] : textures)
        {
            if (steps.size() >= config.maxUploadsPerFrame) break;
            if (texture.targetMip > texture.residentMip && !failedImages.blocked(key, now))
                steps.push_back({&key, &texture, texture.targetMip, {}});
        }

        std::vector<MipRead> waiting;
        uint64_t bytesUploaded = 0;
        for (MipRead& read : completedReads)
        {
            if (steps.size() >= config.maxUploadsPerFrame || bytesUploaded >= config.maxBytesPerFrame)
            {
                waiting.push_back(std::move(read));
                continue;
            }

            const auto it = textures.find(read.key);
            if (it == textures.end() || it->second.serial != read.serial) continue;
            StreamableTexture& texture = it->second;
            texture.reading = false;

            // The plan may have changed since the read began: then only a part of it is still wanted, or nothing.
            const uint32_t end = read.firstMip + static_cast<uint32_t>(read.mips.size());
            const uint32_t first = std::max(read.firstMip, texture.targetMip);
            if (end != texture.residentMip || first >= end || failedImages.blocked(it->first, now)) continue;

            read.mips.erase(read.mips.begin(), read.mips.begin() + (first - read.firstMip));
            bytesUploaded += texture.bytesFrom[first] - texture.bytesFrom[end];
            steps.push_back({&it->first, &texture, first, std::move(read.mips)});
        }
        completedReads = std::move(waiting);

        // One image that finds no memory must not hold back the others, so then each step gets a try of its own.
        const bool allBuilt = buildImages(steps);
        bool pinnedChanged = false;
        for (const ImageStep& step : steps)
        {
            if (!allBuilt && (steps.size() == 1 || !buildImages({&step, 1})))
            {
                failedImages.failed(*step.key, now);
                continue;
            }
            failedImages.forget(*step.key);
            pinnedChanged |= step.texture->pinned;

            if (step.newMips.empty())
            {
                ++stats.evictionsThisFrame;
                continue;
            }
            retries.forget(*step.key);
            ++stats.uploadsThisFrame;
            for (const resource::MipLevelData& mip : step.newMips) stats.bytesUploadedThisFrame += mip.dataSize;
        }
        return pinnedChanged;
    }

    void TextureStreamManager::startReads(TimePoint now)
    {
        struct Wanted
        {
            const core::TextureKey* key;
            StreamableTexture* texture;
        };
        std::vector<Wanted> wanted;
        for (auto& [key, texture] : textures)
        {
            if (texture.targetMip < texture.residentMip && texture.handle && !texture.reading &&
                !retries.blocked(key, now) && !failedImages.blocked(key, now))
                wanted.push_back({&key, &texture});
        }

        // What misses the most levels first, then what is nearest.
        std::sort(wanted.begin(), wanted.end(), [](const Wanted& a, const Wanted& b)
        {
            const uint32_t missingA = a.texture->residentMip - a.texture->targetMip;
            const uint32_t missingB = b.texture->residentMip - b.texture->targetMip;
            if (missingA != missingB) return missingA > missingB;
            if (a.texture->nearestUse != b.texture->nearestUse) return a.texture->nearestUse < b.texture->nearestUse;
            return a.texture->serial < b.texture->serial;
        });

        for (const Wanted& entry : wanted)
        {
            // The mips that wait for their upload count too: this bounds the CPU memory.
            if (pendingReads.size() + completedReads.size() >= config.maxReadsInFlight) break;

            StreamableTexture& texture = *entry.texture;
            const uint32_t first = nextReadMip(texture.bytesFrom.data(), texture.residentMip, texture.targetMip,
                                               config.maxBytesPerFrame);
            const uint32_t last = texture.residentMip - 1;
            try
            {
                pendingReads.push_back({*entry.key, texture.serial, first, std::async(std::launch::async,
                    [handle = texture.handle, first, last]()
                    {
                        std::vector<resource::MipLevelData> mips;
                        try
                        {
                            if (readMips(*handle, first, last, mips)) return mips;
                            vfLogWarning("TextureStreamManager: The mips {} to {} of '{}' could not be read", first, last,
                                         handle->getPath());
                        }
                        catch (const std::exception& e)
                        {
                            // A size read at an offset of the previous file can ask for more memory than there is.
                            vfLogError("TextureStreamManager: Reading the mips {} to {} of '{}' failed: {}", first, last,
                                       handle->getPath(), e.what());
                        }
                        return std::vector<resource::MipLevelData>{};
                    })});
                texture.reading = true;
            }
            catch (const std::exception& e)
            {
                vfLogError("TextureStreamManager: No thread to read '{}': {}", entry.key->path(), e.what());
                retries.failed(*entry.key, now);
            }
        }
    }

    void TextureStreamManager::updateStats()
    {
        stats.totalRegistered = static_cast<uint32_t>(textures.size());
        stats.pendingReads = static_cast<uint32_t>(pendingReads.size());
        stats.pendingUploads = static_cast<uint32_t>(completedReads.size());
        for (const auto& [key, texture] : textures)
        {
            const uint64_t resident = texture.bytesFrom[texture.residentMip];
            stats.vramUsedBytes += static_cast<size_t>(resident);
            if (texture.tailOnly)
            {
                ++stats.tailOnlyCount;
                stats.tailOnlyBytesSaved += static_cast<size_t>(texture.bytesFrom[0] - resident);
            }
            else if (texture.residentMip == 0) ++stats.fullyLoaded;
            else ++stats.partiallyLoaded;
        }
    }
}
