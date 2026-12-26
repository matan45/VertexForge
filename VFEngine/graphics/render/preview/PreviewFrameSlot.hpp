#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace render::preview
{
    // VK-1906: a preview creates its fences, command buffers, colour images and per-image buffers for the
    // swapchain of that moment, and a recreated swapchain can have more images. The acquired index is folded into
    // the slots the preview owns; everything in a slot is covered by the wait for the slot's fence.
    constexpr uint32_t frameSlot(uint32_t imageIndex, size_t fenceCount, size_t colorImageCount)
    {
        const size_t slots = std::min(fenceCount, colorImageCount);
        return slots == 0 ? 0u : static_cast<uint32_t>(imageIndex % slots);
    }
}
