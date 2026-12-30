#pragma once

#include "RenderTextureTypes.hpp"

namespace rendertexture
{
    // VK-1818: whether an OnDemand texture still owes its image after a render call. The scene renderer may not be
    // ready yet (the first frames of Play), and a request dropped then would leave the texture empty.
    constexpr bool keepsRenderRequest(UpdateMode mode, bool submitted)
    {
        return mode == UpdateMode::OnDemand && !submitted;
    }
}
