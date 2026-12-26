#pragma once
#include "resource/TextureStreamHandle.hpp"
#include <cstdint>

namespace render::gpudriven
{
    // VK-1900: a stream handle remembers where each mip lies in the file it opened. When a reimport replaced the file
    // meanwhile, a read lands inside other data and returns any size at all. Only a mip of the expected size may
    // reach the GPU.
    inline bool isMipOfHeader(const resource::TextureStreamHeader& header, uint32_t level,
                              const resource::MipLevelData& mip)
    {
        if (level >= header.mipInfos.size()) return false;
        const auto& expected = header.mipInfos[level];
        return mip.width == expected.width && mip.height == expected.height &&
            mip.dataSize == expected.dataSize && mip.data.size() >= mip.dataSize;
    }

    // The first of the coarse mips that always stay in use. 0 when the image has no more than those.
    inline uint32_t residentTailStart(uint32_t totalMipLevels, uint32_t tailMipCount)
    {
        return totalMipLevels > tailMipCount ? totalMipLevels - tailMipCount : 0;
    }
}
