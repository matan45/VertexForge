#pragma once

#include "../../../core/BindlessConstants.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include "asset/AssetGUID.hpp"
#include "resource/TextureStreamHandle.hpp"
#include <vulkan/vulkan.hpp>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace render::gpudriven
{
    struct StreamImage
    {
        vk::Image image;
        core::VulkanAllocation allocation;
        vk::ImageView view;
    };

    struct StreamableTexture
    {
        StreamImage gpu; // holds the mips from residentMip on, and no others
        resource::TextureStreamHeader header; // of the file that gpu was built from
        asset::AssetGUID guid;                // core::TextureFileMatch::guidOf that file
        // A read in flight keeps it alive. Null: that file is gone, and update() opens the new one.
        std::shared_ptr<resource::TextureStreamHandle> handle;
        std::vector<uint64_t> bytesFrom; // mipBytesFrom(header)
        vk::Format format = vk::Format::eUndefined;
        uint32_t bindlessIndex = core::INVALID_TEXTURE_INDEX; // never changes while the texture is registered

        uint32_t floorMip = 0;    // the mips from here on never leave
        uint32_t residentMip = 0;
        uint32_t targetMip = 0;   // from the last plan
        bool tailOnly = false;    // TextureResidency::TailOnly
        bool pinned = false;      // TextureResidency::Pinned
        bool reading = false;     // a read of finer mips is in flight or waits for its upload

        float nearestUse = std::numeric_limits<float>::max(); // reported since the last update()
        uint64_t lastUsedUpdate = 0;
        uint64_t serial = 0; // new for every load, so that a read of an older file is dropped
    };
}
