#include "Texture.hpp"
#include "TextureFormat.hpp"
#include "Device.hpp"
#include "BufferUtilities.hpp"
#include "ImageUtilities.hpp"
#include "Utilities.hpp"
#include "VulkanMemoryManager.hpp"
#include "resource/ResourceManager.hpp"
#include "resource/Types.hpp"
#include "resource/TextureResource.hpp"
#include "resource/PathResolver.hpp"
#include "asset/AssetRef.hpp"
#include "print/Log.hpp"
#include <imgui_impl_vulkan.h>
#include <vector>

namespace core
{
    namespace
    {
        struct MipUploadParams
        {
            Device& device;
            vk::UniqueCommandPool& commandPool;
            vk::Image& image;
            VulkanAllocation& imageAllocation;
            const std::vector<resource::MipLevelData>& mipData;
            uint32_t width;
            uint32_t height;
            uint32_t mipLevels;
            vk::Format format;
            bool useDataSize;
        };

        vk::DeviceSize computeMipSize(const resource::MipLevelData& mip, bool useDataSize)
        {
            if (useDataSize && mip.dataSize > 0) return mip.dataSize;
            return static_cast<vk::DeviceSize>(mip.width) * mip.height * 4;
        }

        bool stageAndUploadMips(MipUploadParams& p)
        {
            vk::DeviceSize totalSize = 0;
            for (const auto& mip : p.mipData)
                totalSize += computeMipSize(mip, p.useDataSize);

            vk::Buffer stagingBuffer;
            VulkanAllocation stagingAllocation;

            BufferInfoRequest bufferInfo(p.device.getLogicalDevice(), p.device.getPhysicalDevice());
            bufferInfo.size = totalSize;
            bufferInfo.usage = vk::BufferUsageFlagBits::eTransferSrc;
            bufferInfo.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            BufferUtilities::createBuffer(bufferInfo, stagingBuffer, stagingAllocation, p.device.getMemoryManager());

            auto cleanupStaging = [&] {
                BufferUtilities::destroyBuffer(p.device.getLogicalDevice(), stagingBuffer, stagingAllocation, p.device.getMemoryManager());
            };

            void* data = stagingAllocation.mappedPtr;
            if (!data)
            {
                vfLogError("failed to map memory");
                cleanupStaging();
                return false;
            }

            vk::DeviceSize offset = 0;
            for (const auto& mip : p.mipData)
            {
                size_t mipSize = static_cast<size_t>(computeMipSize(mip, p.useDataSize));
                if (mip.data.empty() || mip.data.size() < mipSize)
                {
                    vfLogError("Mip data is empty or too small (expected {}, got {})", mipSize, mip.data.size());
                    cleanupStaging();
                    return false;
                }
                memcpy(static_cast<char*>(data) + offset, mip.data.data(), mipSize);
                offset += mipSize;
            }

            ImageInfoRequest imageInfo(p.device.getLogicalDevice(), p.device.getPhysicalDevice());
            imageInfo.width = p.width;
            imageInfo.height = p.height;
            imageInfo.mipLevels = p.mipLevels;
            imageInfo.format = p.format;
            imageInfo.tiling = vk::ImageTiling::eOptimal;
            imageInfo.usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
            imageInfo.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            ImageUtilities::createImage(imageInfo, p.image, p.imageAllocation, p.device.getMemoryManager());

            auto cmdA = Utilities::beginSingleTimeCommands(p.device.getLogicalDevice(), p.commandPool.get());
            ImageUtilities::transitionImageLayout(cmdA.get(), p.image, vk::ImageLayout::eUndefined,
                                                  vk::ImageLayout::eTransferDstOptimal, vk::ImageAspectFlagBits::eColor, 1, p.mipLevels);
            Utilities::endSingleTimeCommands(p.device, cmdA);

            {
                auto copyCmd = Utilities::beginSingleTimeCommands(p.device.getLogicalDevice(), p.commandPool.get());
                std::vector<vk::BufferImageCopy> regions;
                regions.reserve(p.mipLevels);
                offset = 0;

                for (uint32_t level = 0; level < p.mipLevels; ++level)
                {
                    const auto& mip = p.mipData[level];
                    vk::BufferImageCopy region{};
                    region.bufferOffset = offset;
                    region.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;
                    region.imageSubresource.mipLevel = level;
                    region.imageSubresource.baseArrayLayer = 0;
                    region.imageSubresource.layerCount = 1;
                    region.imageOffset = vk::Offset3D{0, 0, 0};
                    region.imageExtent = vk::Extent3D{mip.width, mip.height, 1};
                    regions.push_back(region);
                    offset += computeMipSize(mip, p.useDataSize);
                }

                copyCmd.get().copyBufferToImage(stagingBuffer, p.image, vk::ImageLayout::eTransferDstOptimal, regions);
                Utilities::endSingleTimeCommands(p.device, copyCmd);
            }

            auto cmdB = Utilities::beginSingleTimeCommands(p.device.getLogicalDevice(), p.commandPool.get());
            ImageUtilities::transitionImageLayout(cmdB.get(), p.image, vk::ImageLayout::eTransferDstOptimal,
                                                  vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageAspectFlagBits::eColor, 1, p.mipLevels);
            Utilities::endSingleTimeCommands(p.device, cmdB);

            cleanupStaging();
            return true;
        }

        void finalizeTexture(Texture& tex, Device& device, vk::Image image, vk::Format format,
                             uint32_t mipLevels, bool isEditor)
        {
            ImageViewInfoRequest imageViewRequest(device.getLogicalDevice(), image);
            imageViewRequest.format = format;
            imageViewRequest.mipLevels = mipLevels;
            vk::ImageView imageView;
            ImageUtilities::createImageView(imageViewRequest, imageView);

            // Access through public getters after loading, the view is set through the load method chain
        }
    }

    void Texture::loadHDRFromFile(std::string_view filePath, bool isEditor)
    {
        auto textureData = resource::ResourceManager::loadHDRAsync(asset::AssetRef::fromPath(std::string(filePath)),
            resource::LoadHint{.importance = resource::LoadImportance::Critical}); // this thread waits for it
        auto texturePtr = textureData.get();

        if (!texturePtr || texturePtr->mipData.empty())
        {
            vfLogError("Failed to load HDR texture from: {}", filePath);
            return;
        }

        imageData = {texturePtr->width, texturePtr->height, texturePtr->numbersOfChannels, texturePtr->mipLevels};
        vk::Format hdrFormat = resolveTextureFormat(texturePtr->compressionFormat, vk::Format::eR32G32B32A32Sfloat);

        MipUploadParams params{device, commandPool, image, imageAllocation, texturePtr->mipData,
                               texturePtr->width, texturePtr->height, texturePtr->mipLevels, hdrFormat, true};
        if (!stageAndUploadMips(params)) return;

        // Never releaseCPUData() here: ResourceManager may hand the same object to another loader, which would then
        // find no pixels. They go when the last owner drops it.
        createSampler(texturePtr->mipLevels);

        ImageViewInfoRequest imageViewRequest(device.getLogicalDevice(), image);
        imageViewRequest.format = hdrFormat;
        imageViewRequest.mipLevels = texturePtr->mipLevels;
        ImageUtilities::createImageView(imageViewRequest, imageView);

        if (isEditor)
        {
            isEditorTexture = true;
            descriptorSet = ImGui_ImplVulkan_AddTexture(sampler, imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            createPerMipViews(hdrFormat);
        }
    }

    bool Texture::loadHDRFromData(const resource::HDRData& hdrData, bool isEditor)
    {
        if (hdrData.mipData.empty())
        {
            vfLogError("HDR data is empty");
            return false;
        }

        imageData = {hdrData.width, hdrData.height, hdrData.numbersOfChannels, hdrData.mipLevels};
        vk::Format hdrFormat = resolveTextureFormat(hdrData.compressionFormat, vk::Format::eR32G32B32A32Sfloat);

        MipUploadParams params{device, commandPool, image, imageAllocation, hdrData.mipData,
                               hdrData.width, hdrData.height, hdrData.mipLevels, hdrFormat, true};
        if (!stageAndUploadMips(params)) return false;

        createSampler(hdrData.mipLevels);

        ImageViewInfoRequest imageViewRequest(device.getLogicalDevice(), image);
        imageViewRequest.format = hdrFormat;
        imageViewRequest.mipLevels = hdrData.mipLevels;
        ImageUtilities::createImageView(imageViewRequest, imageView);

        if (isEditor)
        {
            isEditorTexture = true;
            descriptorSet = ImGui_ImplVulkan_AddTexture(sampler, imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            createPerMipViews(hdrFormat);
        }
        return true;
    }

    bool Texture::loadTextureFromFile(std::string_view filePath, vk::Format format, bool isEditor)
    {
        std::shared_ptr<resource::TextureData> texturePtr;

        if (isEditor)
        {
            // Built-in engine resource (e.g. "../../resources/editor/atlasIcons.vfImage").
            // Bypass AssetRef/AssetDatabase: no GUID, no .vfmeta. Resolve via PathResolver
            // (dev: unchanged; exported: ../../resources/ -> resources/) and read directly,
            // mirroring BRDFLUTGenerator::loadFromFile. NOTE: here isEditor doubles as
            // "this is an engine resource" in addition to its ImGui-descriptor meaning below.
            std::string resolvedPath = resource::PathResolver::resolveEnginePath(std::string(filePath));
            auto data = resource::TextureResource::loadTexture(resolvedPath);
            if (!data.mipData.empty())
                texturePtr = std::make_shared<resource::TextureData>(std::move(data));
        }
        else
        {
            // Critical because this thread waits for it: any other load may stay queued behind the concurrency
            // limit or the memory gate (ResourceLoadScheduler::dispatchPending).
            texturePtr = resource::ResourceManager::loadTextureAsync(
                asset::AssetRef::fromPath(std::string(filePath)),
                resource::LoadHint{.importance = resource::LoadImportance::Critical}).get();
        }

        if (!texturePtr || texturePtr->mipData.empty())
        {
            vfLogError("Failed to load texture from: {}", filePath);
            return false;
        }

        imageData = {texturePtr->width, texturePtr->height, texturePtr->numbersOfChannels, texturePtr->mipLevels};
        requestedFormat = format;
        vk::Format resolvedFormat = resolveTextureFormat(texturePtr->compressionFormat, format);

        bool isCompressed = (texturePtr->compressionFormat != resource::TextureCompressionFormat::Uncompressed);
        MipUploadParams params{device, commandPool, image, imageAllocation, texturePtr->mipData,
                               texturePtr->width, texturePtr->height, texturePtr->mipLevels, resolvedFormat, isCompressed};
        if (!stageAndUploadMips(params)) return false;

        createSampler(texturePtr->mipLevels);

        ImageViewInfoRequest imageViewRequest(device.getLogicalDevice(), image);
        imageViewRequest.format = resolvedFormat;
        imageViewRequest.mipLevels = texturePtr->mipLevels;
        ImageUtilities::createImageView(imageViewRequest, imageView);

        if (isEditor)
        {
            isEditorTexture = true;
            descriptorSet = ImGui_ImplVulkan_AddTexture(sampler, imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            createPerMipViews(resolvedFormat);
        }

        return true;
    }

    bool Texture::loadTextureFromData(const resource::TextureData& textureData, vk::Format format, bool isEditor)
    {
        if (textureData.mipData.empty())
        {
            vfLogError("Texture data is empty");
            return false;
        }

        imageData = {textureData.width, textureData.height, textureData.numbersOfChannels, textureData.mipLevels};
        requestedFormat = format;
        vk::Format resolvedFormat = resolveTextureFormat(textureData.compressionFormat, format);

        bool isCompressed = (textureData.compressionFormat != resource::TextureCompressionFormat::Uncompressed);
        MipUploadParams params{device, commandPool, image, imageAllocation, textureData.mipData,
                               textureData.width, textureData.height, textureData.mipLevels, resolvedFormat, isCompressed};
        if (!stageAndUploadMips(params)) return false;

        createSampler(textureData.mipLevels);

        ImageViewInfoRequest imageViewRequest(device.getLogicalDevice(), image);
        imageViewRequest.format = resolvedFormat;
        imageViewRequest.mipLevels = textureData.mipLevels;
        ImageUtilities::createImageView(imageViewRequest, imageView);

        if (isEditor)
        {
            isEditorTexture = true;
            descriptorSet = ImGui_ImplVulkan_AddTexture(sampler, imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            createPerMipViews(resolvedFormat);
        }
        return true;
    }
}
