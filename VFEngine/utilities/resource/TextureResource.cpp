#include "../print/Log.hpp"
#include "TextureResource.hpp"
#include "EndianUtils.hpp"
#include "TextureMipLayout.hpp"
#include "VFSHelpers.hpp"

#include <sstream>
#include <bit>  // For std::bit_cast

namespace resource
{
    namespace
    {
        constexpr uint32_t kMaxTextureSize = 16384;
        constexpr uint32_t kMaxChannels = 4;
        constexpr uint32_t kMaxMipLevels = 16;

        // Empty when the version is the one this engine reads.
        std::string readVersionProblem(std::istream& file)
        {
            const uint32_t major = endian::readLE<uint32_t>(file);
            const uint32_t minor = endian::readLE<uint32_t>(file);
            const uint32_t patch = endian::readLE<uint32_t>(file);
            if (AssetFormatVersion::matches(major, minor, patch)) return {};
            return fmt::format("Incompatible format version {}.{}.{}, expected {}.{}.{}. Re-import required.", major, minor,
                               patch, AssetFormatVersion::major, AssetFormatVersion::minor, AssetFormatVersion::patch);
        }

        // Empty when the numbers of the header can be true.
        std::string shapeProblem(uint32_t width, uint32_t height, uint32_t channels, uint32_t mipLevels)
        {
            if (width == 0 || height == 0) return fmt::format("{}x{} is no valid size", width, height);
            if (channels == 0 || channels > kMaxChannels) return fmt::format("{} channels are not valid", channels);
            if (mipLevels == 0 || mipLevels > kMaxMipLevels) return fmt::format("{} mip levels are not valid", mipLevels);
            return {};
        }
    }

    TextureData TextureResource::loadTexture(std::string_view path, std::string* error)
    {
        const auto fail = [&](const std::string& reason) -> TextureData
        {
            vfLogError("Texture '{}' was not loaded: {}", path, reason);
            if (error) *error = reason;
            return {};
        };

        if (path.empty()) return fail("no path was given");

        // Read entire file via VFS
        auto data = resource::readFileBytes(std::string(path));
        if (data.empty()) return fail("the file is missing, empty or cannot be read");

        std::string dataStr(data.begin(), data.end());
        std::istringstream inFile(dataStr, std::ios::binary);

        resource::TextureData textureData;

        // Read header file type (single byte, endian-safe)
        uint8_t headerFileType = endian::readLE<uint8_t>(inFile);
        textureData.headerFileType = static_cast<resource::FileType>(headerFileType);

        if (const std::string problem = readVersionProblem(inFile); !problem.empty()) return fail(problem);

        // Read texture dimensions (endian-safe)
        textureData.width = endian::readLE<uint32_t>(inFile);
        textureData.height = endian::readLE<uint32_t>(inFile);
        textureData.numbersOfChannels = endian::readLE<uint32_t>(inFile);
        textureData.mipLevels = endian::readLE<uint32_t>(inFile);

        if (const std::string problem = shapeProblem(textureData.width, textureData.height,
                                                     textureData.numbersOfChannels, textureData.mipLevels);
            !problem.empty())
        {
            return fail(problem);
        }
        if (textureData.width > kMaxTextureSize || textureData.height > kMaxTextureSize)
        {
            return fail(fmt::format("{}x{} is larger than {}x{}", textureData.width, textureData.height, kMaxTextureSize,
                                    kMaxTextureSize));
        }

        // Read compression format
        uint8_t compressionByte = endian::readLE<uint8_t>(inFile);
        textureData.compressionFormat = static_cast<TextureCompressionFormat>(compressionByte);

        bool isCompressed = (textureData.compressionFormat != TextureCompressionFormat::Uncompressed);
        const TextureMipLayout layout{textureData.width, textureData.height, textureData.compressionFormat};

        textureData.mipLevels = layout.usableLevels(textureData.mipLevels);
        textureData.mipData.reserve(textureData.mipLevels);

        for (uint32_t level = 0; level < textureData.mipLevels; ++level)
        {
            MipLevelData mipLevel;
            mipLevel.width = endian::readLE<uint32_t>(inFile);
            mipLevel.height = endian::readLE<uint32_t>(inFile);
            mipLevel.dataSize = endian::readLE<uint32_t>(inFile);

            if (const std::string problem = layout.problem(inFile, data.size(), level, mipLevel.width, mipLevel.height,
                                                           mipLevel.dataSize);
                !problem.empty())
            {
                return fail(problem);
            }

            if (isCompressed)
            {
                // Read compressed data directly (no BGRA swap needed)
                mipLevel.data.resize(mipLevel.dataSize);
                inFile.read(reinterpret_cast<char*>(mipLevel.data.data()), mipLevel.dataSize);
            }
            else
            {
                // Read pixel data with BGRA->RGBA swap
                TGAReader::readTGA(inFile, mipLevel.width, mipLevel.height, mipLevel.data);
                mipLevel.dataSize = static_cast<uint32_t>(mipLevel.data.size());
            }

            textureData.mipData.push_back(std::move(mipLevel));
        }

        return textureData;
    }

    HDRData TextureResource::loadHDR(std::string_view path, std::string* error)
    {
        const auto fail = [&](const std::string& reason) -> HDRData
        {
            vfLogError("HDR texture '{}' was not loaded: {}", path, reason);
            if (error) *error = reason;
            return {};
        };

        if (path.empty()) return fail("no path was given");

        auto data = resource::readFileBytes(std::string(path));
        if (data.empty()) return fail("the file is missing, empty or cannot be read");

        std::string dataStr(data.begin(), data.end());
        std::istringstream inFile(dataStr, std::ios::binary);

        resource::HDRData hdrData;

        uint8_t headerFileType = endian::readLE<uint8_t>(inFile);
        hdrData.headerFileType = static_cast<resource::FileType>(headerFileType);

        if (const std::string problem = readVersionProblem(inFile); !problem.empty()) return fail(problem);

        hdrData.width = endian::readLE<uint32_t>(inFile);
        hdrData.height = endian::readLE<uint32_t>(inFile);
        hdrData.numbersOfChannels = endian::readLE<uint32_t>(inFile);
        hdrData.mipLevels = endian::readLE<uint32_t>(inFile);

        if (const std::string problem = shapeProblem(hdrData.width, hdrData.height, hdrData.numbersOfChannels,
                                                     hdrData.mipLevels);
            !problem.empty())
        {
            return fail(problem);
        }

        // Read compression format
        uint8_t compressionByte = endian::readLE<uint8_t>(inFile);
        hdrData.compressionFormat = static_cast<TextureCompressionFormat>(compressionByte);
        const TextureMipLayout layout{hdrData.width, hdrData.height, hdrData.compressionFormat, true};

        hdrData.mipLevels = layout.usableLevels(hdrData.mipLevels);
        hdrData.mipData.reserve(hdrData.mipLevels);

        for (uint32_t level = 0; level < hdrData.mipLevels; ++level)
        {
            MipLevelData mipLevel;
            mipLevel.width = endian::readLE<uint32_t>(inFile);
            mipLevel.height = endian::readLE<uint32_t>(inFile);
            mipLevel.dataSize = endian::readLE<uint32_t>(inFile);

            if (const std::string problem = layout.problem(inFile, data.size(), level, mipLevel.width, mipLevel.height,
                                                           mipLevel.dataSize);
                !problem.empty())
            {
                return fail(problem);
            }

            mipLevel.data.resize(mipLevel.dataSize);
            inFile.read(reinterpret_cast<char*>(mipLevel.data.data()), mipLevel.dataSize);

            hdrData.mipData.push_back(std::move(mipLevel));
        }

        return hdrData;
    }

    void HDRReader::readHDR(std::istream& file, int width, int height, int channels, std::vector<float>& pixels)
    {
        size_t pixelCount = static_cast<size_t>(width) * height * channels;
        pixels.resize(pixelCount);

        for (size_t i = 0; i < pixelCount; ++i)
        {
            pixels[i] = endian::readLE<float>(file);
        }
    }

    void TGAReader::readTGA(std::istream& file, int width, int height,
                            std::vector<unsigned char>& pixelData)
    {
        size_t pixelDataSize = width * height * 4;
        pixelData.resize(pixelDataSize);

        file.read(reinterpret_cast<char*>(pixelData.data()), pixelDataSize);

        for (size_t i = 0; i < pixelDataSize; i += 4)
        {
            std::swap(pixelData[i], pixelData[i + 2]); // Swap B and R
        }
    }
}
