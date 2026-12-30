#pragma once

#include <algorithm>
#include <cstdint>

namespace render::common
{
    // vkCmdUpdateBuffer writes at most this many bytes, so larger data goes in several calls.
    inline constexpr uint64_t maxInlineUpdateBytes = 65536;

    // Calls write(offset, bytes) for each part of size, in order.
    template <typename Write>
    void forEachUpdateChunk(uint64_t size, Write&& write)
    {
        for (uint64_t offset = 0; offset < size; offset += maxInlineUpdateBytes)
            write(offset, std::min(maxInlineUpdateBytes, size - offset));
    }
}
