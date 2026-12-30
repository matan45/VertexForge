#pragma once
#include <cstdint>

namespace render::preview
{
    // Editor previews and thumbnails do not follow the window. The panel scales the image, and its camera already has
    // the panel's aspect ratio.
    inline constexpr uint32_t PREVIEW_WIDTH = 1920;
    inline constexpr uint32_t PREVIEW_HEIGHT = 1080;
}
