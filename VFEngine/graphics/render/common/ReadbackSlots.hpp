#pragma once

#include "../../core/GraphicsConstants.hpp"

#include <array>
#include <cstdint>
#include <optional>

namespace render::common
{
    // Which copy of a GPU result the CPU may read. The copy of the previous frame may still run, so a frame reads the
    // slot it is about to overwrite: frames end in order, and the one that used that slot is at least two frames old.
    // In every frame: takeFinished() first, then record() at most once.
    class ReadbackSlots
    {
    public:
        // The slot with a finished copy that was not taken yet.
        std::optional<uint32_t> takeFinished()
        {
            if (!recorded[next]) return std::nullopt;
            recorded[next] = false;
            return next;
        }

        // The slot to copy into.
        uint32_t record()
        {
            const uint32_t slot = next;
            recorded[slot] = true;
            next = (next + 1) % static_cast<uint32_t>(recorded.size());
            return slot;
        }

        // No copy recorded before this call is ever taken. The GPU may still write them.
        void dropRecorded() { recorded.fill(false); }

    private:
        std::array<bool, core::MAX_FRAMES_IN_FLIGHT> recorded{};
        uint32_t next = 0;
    };
}
