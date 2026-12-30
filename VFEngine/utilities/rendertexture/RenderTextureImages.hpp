#pragma once
#include <cstdint>

namespace rendertexture
{
    // The image after the one shown last. With two or more images it is never the shown one, which the texture's own
    // pass may sample.
    constexpr uint32_t nextImage(uint32_t shown, uint32_t count)
    {
        return (shown + 1) % count;
    }
}
