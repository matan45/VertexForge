#pragma once
#include <cstdint>

namespace core
{
    inline constexpr uint32_t THUMBNAIL_IDLE_FRAMES = 30;    // the Content Browser asks for a few per frame
    inline constexpr uint32_t MAX_THUMBNAIL_MATERIALS = 128; // the first descriptor pool of a mesh pipeline holds 256

    // Whether to free what the drawn materials brought (VK-1936). Only between two jobs.
    constexpr bool releasesThumbnailMaterials(uint32_t drawnMaterials, uint32_t idleFrames)
    {
        return drawnMaterials > 0 &&
               (idleFrames >= THUMBNAIL_IDLE_FRAMES || drawnMaterials >= MAX_THUMBNAIL_MATERIALS);
    }
}
