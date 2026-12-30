#pragma once

#include <cstdint>

namespace render::shadow
{
    // Frames since the screen last sampled a virtual shadow page. A new light's pages are stamped with a frame in the
    // future (their grace period), so a stamp that has not passed yet has age 0: the plain unsigned subtraction wrapped
    // to a huge age and evicted exactly the pages the stamp protects.
    [[nodiscard]] constexpr uint32_t shadowPageAge(uint32_t frame, uint32_t lastUsedFrame) noexcept
    {
        return lastUsedFrame < frame ? frame - lastUsedFrame : 0;
    }
}
