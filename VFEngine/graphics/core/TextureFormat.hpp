#pragma once
#include <vulkan/vulkan.hpp>
#include "resource/Types.hpp"

namespace core
{
    // The Vulkan format of a .vfImage / .vfHdr. The file decides the block compression, the consumer decides sRGB or
    // linear through uncompressedFormat. No Vulkan device, so the tests can call it.
    inline vk::Format resolveTextureFormat(resource::TextureCompressionFormat compression, vk::Format uncompressedFormat)
    {
        switch (compression)
        {
            case resource::TextureCompressionFormat::BC7:
                return (uncompressedFormat == vk::Format::eR8G8B8A8Srgb || uncompressedFormat == vk::Format::eB8G8R8A8Srgb)
                    ? vk::Format::eBc7SrgbBlock : vk::Format::eBc7UnormBlock;
            case resource::TextureCompressionFormat::BC6H:
                return vk::Format::eBc6HUfloatBlock;
            default:
                return uncompressedFormat;
        }
    }
}
