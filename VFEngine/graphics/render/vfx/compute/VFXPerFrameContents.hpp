#pragma once

#include "../../../core/GraphicsConstants.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace render::vfx
{
    // The CPU's side of a buffer that the GPU reads in every frame. The main thread writes only these contents: the
    // GPU may still read the copies of the frames in flight. Once a frame's copy is free, flush() writes what that
    // copy does not hold yet, so contents that change rarely are not copied in every frame.
    class VFXPerFrameContents
    {
    private:
        struct ByteRange
        {
            size_t begin = 0;
            size_t end = 0;
        };

        std::vector<std::byte> bytes;
        std::array<ByteRange, core::MAX_FRAMES_IN_FLIGHT> missing{}; // what each copy does not hold yet

    public:
        // Zeroed contents, for copies that are zeroed too.
        void reset(size_t size)
        {
            bytes.assign(size, std::byte{0});
            missing = {};
        }

        void* data() { return bytes.data(); }

        void markChanged(size_t offset, size_t size)
        {
            for (ByteRange& range : missing)
            {
                const bool upToDate = range.begin == range.end;
                range.begin = upToDate ? offset : std::min(range.begin, offset);
                range.end = upToDate ? offset + size : std::max(range.end, offset + size);
            }
        }

        void flush(uint32_t copy, void* copyMemory)
        {
            const ByteRange range = missing[copy];
            missing[copy] = {};
            if (range.begin != range.end)
            {
                std::memcpy(static_cast<std::byte*>(copyMemory) + range.begin, bytes.data() + range.begin,
                            range.end - range.begin);
            }
        }
    };
}
