#include "TextureStreamHandle.hpp"
#include "EndianUtils.hpp"
#include "TextureMipLayout.hpp"
#include "../print/Log.hpp"
#include "../config/Config.hpp"

namespace resource
{
    namespace
    {
        // The file is opened for each read: thousands of textures would hold too many OS file handles.
        bool reopenFile(const std::string& filePath, std::ifstream& file)
        {
            if (resource::VirtualFileSystem::instance().isArchiveMode())
            {
                auto region = resource::VirtualFileSystem::instance().openStream(filePath);
                if (!region)
                {
                    vfLogError("TextureStreamHandle: Failed to re-open file from archive for mip read: {}", filePath);
                    return false;
                }
                file = std::move(region->stream);
            }
            else
            {
                file.open(filePath, std::ios::binary);
            }

            if (!file)
            {
                vfLogError("TextureStreamHandle: Failed to re-open file for mip read: {}", filePath);
                return false;
            }
            return true;
        }

        bool readLevel(std::ifstream& file, const TextureStreamHeader& header, std::streampos baseOffset,
                       uint32_t level, const std::string& filePath, MipLevelData& out)
        {
            const auto& mipInfo = header.mipInfos[level];

            // Seek to the mip's file position (baseOffset + relative offset)
            file.seekg(baseOffset + mipInfo.fileOffset);
            if (!file)
            {
                vfLogError("TextureStreamHandle: Failed to seek to mip level {} in {}", level, filePath);
                return false;
            }

            const uint32_t mipWidth = endian::readLE<uint32_t>(file);
            const uint32_t mipHeight = endian::readLE<uint32_t>(file);
            const uint32_t mipDataSize = endian::readLE<uint32_t>(file);

            // When the file was rewritten after the header was read, this lands inside other data. Those numbers must
            // not decide how much memory is taken. An uncompressed mip has its size from its dimensions.
            const bool compressed = header.compression != TextureCompressionFormat::Uncompressed;
            if (!file || mipWidth != mipInfo.width || mipHeight != mipInfo.height ||
                (compressed && mipDataSize != mipInfo.dataSize))
            {
                vfLogError("TextureStreamHandle: Mip level {} of {} is not what the header says", level, filePath);
                return false;
            }

            out.width = mipInfo.width;
            out.height = mipInfo.height;
            out.dataSize = mipInfo.dataSize;
            out.data.resize(mipInfo.dataSize);
            file.read(reinterpret_cast<char*>(out.data.data()), static_cast<std::streamsize>(mipInfo.dataSize));
            if (!file)
            {
                vfLogError("TextureStreamHandle: Failed to read mip level {} data in {}", level, filePath);
                return false;
            }

            if (!compressed)
            {
                // TGA order: BGRA -> RGBA
                for (size_t i = 0; i + 3 < out.data.size(); i += 4) std::swap(out.data[i], out.data[i + 2]);
            }
            return true;
        }
    }

    TextureStreamHandle::~TextureStreamHandle() = default;

    TextureStreamHandle::TextureStreamHandle(TextureStreamHandle&& other) noexcept
        : header(std::move(other.header)),
          filePath(std::move(other.filePath)),
          archiveFilePath(std::move(other.archiveFilePath)),
          baseOffset(other.baseOffset)
    {
    }

    TextureStreamHandle& TextureStreamHandle::operator=(TextureStreamHandle&& other) noexcept
    {
        if (this != &other)
        {
            header = std::move(other.header);
            filePath = std::move(other.filePath);
            archiveFilePath = std::move(other.archiveFilePath);
            baseOffset = other.baseOffset;
        }
        return *this;
    }

    bool TextureStreamHandle::openStream(std::string_view path)
    {
        filePath = std::string(path);

        // Open file temporarily to parse header and record mip offsets, then close.
        // The file is re-opened on demand for each readMipLevel call to avoid
        // holding OS file descriptors for potentially thousands of textures.
        std::ifstream file;
        uint64_t fileEnd = 0; // of the texture, which may lie inside an archive

        if (resource::VirtualFileSystem::instance().isArchiveMode())
        {
            auto region = resource::VirtualFileSystem::instance().openStream(filePath);
            if (region)
            {
                baseOffset = region->baseOffset;
                fileEnd = static_cast<uint64_t>(std::streamoff{baseOffset}) + region->regionSize;
                file = std::move(region->stream);
                // Store the archive path for re-opening in readMipLevel
                // The stream's underlying file is the archive file
                archiveFilePath = filePath;
            }
            else
            {
                vfLogError("TextureStreamHandle: Failed to open file from archive: {}", filePath);
                return false;
            }
        }
        else
        {
            file.open(filePath, std::ios::binary | std::ios::ate);
            if (file)
            {
                fileEnd = static_cast<uint64_t>(std::streamoff{file.tellg()});
                file.seekg(0);
            }
        }

        if (!file)
        {
            vfLogError("TextureStreamHandle: Failed to open file: {}", filePath);
            return false;
        }

        if (!parseHeader(file, fileEnd))
        {
            filePath.clear();
            return false;
        }

        return true;
    }

    void TextureStreamHandle::close()
    {
        header = {};
        filePath.clear();
        archiveFilePath.clear();
        baseOffset = 0;
    }

    bool TextureStreamHandle::parseHeader(std::ifstream& file, uint64_t fileEnd)
    {
        // Read file type byte
        uint8_t headerFileType = endian::readLE<uint8_t>(file);
        header.headerFileType = static_cast<FileType>(headerFileType);

        // Read and validate version
        uint32_t majorVersion = endian::readLE<uint32_t>(file);
        uint32_t minorVersion = endian::readLE<uint32_t>(file);
        uint32_t patchVersion = endian::readLE<uint32_t>(file);

        if (!AssetFormatVersion::matches(majorVersion, minorVersion, patchVersion))
        {
            vfLogError("TextureStreamHandle: Incompatible file version: {}.{}.{}, expected {}.{}.{}. path: {}",
                       majorVersion, minorVersion, patchVersion,
                       AssetFormatVersion::major, AssetFormatVersion::minor, AssetFormatVersion::patch, filePath);
            return false;
        }

        // Read texture dimensions
        header.width = endian::readLE<uint32_t>(file);
        header.height = endian::readLE<uint32_t>(file);
        header.channels = endian::readLE<uint32_t>(file);
        header.mipLevels = endian::readLE<uint32_t>(file);

        if (header.width == 0 || header.height == 0 || header.mipLevels == 0 || header.mipLevels > 16)
        {
            vfLogError("TextureStreamHandle: Invalid texture dimensions {}x{} or mip count {} in {}",
                       header.width, header.height, header.mipLevels, filePath);
            return false;
        }

        // Read compression format
        uint8_t compressionByte = endian::readLE<uint8_t>(file);
        header.compression = static_cast<TextureCompressionFormat>(compressionByte);

        // Now scan through mip levels to record file offsets
        // Each mip in the file is: [width(4) height(4) dataSize(4) data(dataSize)]
        const TextureMipLayout layout{header.width, header.height, header.compression};
        header.mipLevels = layout.usableLevels(header.mipLevels);
        header.mipInfos.resize(header.mipLevels);

        for (uint32_t level = 0; level < header.mipLevels; ++level)
        {
            // Record position before reading mip header (relative to entry start)
            header.mipInfos[level].fileOffset = file.tellg() - baseOffset;

            uint32_t mipWidth = endian::readLE<uint32_t>(file);
            uint32_t mipHeight = endian::readLE<uint32_t>(file);
            uint32_t mipDataSize = endian::readLE<uint32_t>(file);

            if (const std::string problem = layout.problem(file, fileEnd, level, mipWidth, mipHeight, mipDataSize);
                !problem.empty())
            {
                vfLogError("TextureStreamHandle: '{}' was not opened: {}", filePath, problem);
                return false;
            }

            header.mipInfos[level].width = mipWidth;
            header.mipInfos[level].height = mipHeight;

            if (header.compression == TextureCompressionFormat::Uncompressed)
            {
                // Uncompressed: TGA stores width*height*4, but dataSize from file
                // may differ; for streaming we need to know what to read
                header.mipInfos[level].dataSize = mipWidth * mipHeight * 4;
            }
            else
            {
                header.mipInfos[level].dataSize = mipDataSize;
            }

            // Skip past this mip's pixel data
            file.seekg(static_cast<std::streamoff>(header.mipInfos[level].dataSize), std::ios::cur);
        }

        return true;
    }

    bool TextureStreamHandle::readMipLevel(uint32_t level, MipLevelData& out)
    {
        if (level >= header.mipLevels)
        {
            vfLogError("TextureStreamHandle: Mip level {} out of range (max {})", level, header.mipLevels);
            return false;
        }

        std::lock_guard lock(fileMutex);
        std::ifstream file;
        return reopenFile(filePath, file) && readLevel(file, header, baseOffset, level, filePath, out);
    }

    bool TextureStreamHandle::readMipRange(uint32_t fromLevel, uint32_t toLevel, std::vector<MipLevelData>& out)
    {
        if (fromLevel > toLevel || toLevel >= header.mipLevels)
        {
            vfLogError("TextureStreamHandle: Invalid mip range [{}, {}] (max {})",
                       fromLevel, toLevel, header.mipLevels - 1);
            return false;
        }

        std::lock_guard lock(fileMutex);
        std::ifstream file;
        if (!reopenFile(filePath, file)) return false;

        out.resize(toLevel - fromLevel + 1);
        for (uint32_t level = fromLevel; level <= toLevel; ++level)
        {
            if (!readLevel(file, header, baseOffset, level, filePath, out[level - fromLevel])) return false;
        }
        return true;
    }

    std::unique_ptr<TextureStreamHandle> TextureStreamResource::openStream(std::string_view path)
    {
        auto handle = std::make_unique<TextureStreamHandle>();
        if (!handle->openStream(path))
        {
            return nullptr;
        }
        return handle;
    }
}
