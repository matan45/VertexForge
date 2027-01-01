#pragma once
#include "../print/Log.hpp"
#include "Types.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <istream>
#include <limits>
#include <string>

namespace resource
{
    // What the header of a .vfImage or .vfHdr says about each of its mip levels. The GPU copies as many bytes as size and
    // format need, whatever the file holds, so a level with fewer must not get there.
    struct TextureMipLayout
    {
        uint32_t width = 0;
        uint32_t height = 0;
        TextureCompressionFormat format = TextureCompressionFormat::Uncompressed;
        bool hdr = false; // uncompressed pixels are four floats, not four bytes

        // How many of the file's levels to read. Vulkan allows none after the first 1x1 level, but a DDS or KTX file can
        // have more, and the importers keep them.
        uint32_t usableLevels(uint32_t mipLevels) const
        {
            return std::min(mipLevels, static_cast<uint32_t>(std::bit_width(std::max(width, height))));
        }

        // Why a level cannot be used, empty when it can. The numbers were just read from the file, which ends at fileEnd.
        // Ask before memory is taken for them: a damaged size asks for gigabytes.
        std::string problem(std::istream& file, uint64_t fileEnd, uint32_t level, uint32_t mipWidth, uint32_t mipHeight,
                            uint32_t mipDataSize) const
        {
            if (format != TextureCompressionFormat::Uncompressed && format != TextureCompressionFormat::BC7 &&
                format != TextureCompressionFormat::BC6H)
            {
                return fmt::format("compression format {} is not known", static_cast<uint32_t>(format));
            }

            const std::string cutOff = fmt::format("mip level {} is damaged or cut off", level);
            if (!file) return cutOff;
            const auto position = static_cast<uint64_t>(std::streamoff{file.tellg()});
            const uint64_t bytesLeft = fileEnd > position ? fileEnd - position : 0;

            const uint32_t expectedWidth = std::max(1u, width >> level);
            const uint32_t expectedHeight = std::max(1u, height >> level);
            if (mipWidth != expectedWidth || mipHeight != expectedHeight)
            {
                return fmt::format("mip level {} is {}x{} instead of {}x{}", level, mipWidth, mipHeight, expectedWidth,
                                   expectedHeight);
            }

            // Both compare by division: the product of two damaged numbers can overflow.
            if (format == TextureCompressionFormat::Uncompressed && !hdr)
            {
                // The size comes from the dimensions: files exist whose data size is 0.
                const uint64_t most = std::min<uint64_t>(bytesLeft, std::numeric_limits<uint32_t>::max());
                return uint64_t{mipWidth} * mipHeight > most / 4 ? cutOff : std::string{};
            }

            if (mipDataSize > bytesLeft) return cutOff;
            const bool blocks = format != TextureCompressionFormat::Uncompressed; // of 4x4 pixels
            const uint64_t columns = blocks ? (uint64_t{mipWidth} + 3) / 4 : mipWidth;
            const uint64_t rows = blocks ? (uint64_t{mipHeight} + 3) / 4 : mipHeight;
            if (columns * rows > mipDataSize / 16) // a block and a pixel of four floats are both 16 bytes
            {
                return fmt::format("mip level {} has {} bytes, too few for {}x{}", level, mipDataSize, mipWidth, mipHeight);
            }
            return {};
        }
    };
}
