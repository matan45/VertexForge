#pragma once
#include "RenderTextureTypes.hpp"

#include <unordered_set>
#include <vector>

namespace rendertexture
{
    // The textures that no component names any more, in the order of 'alive'.
    inline std::vector<RenderTextureId> unownedTextures(const std::vector<RenderTextureId>& alive,
                                                        const std::unordered_set<RenderTextureId>& named)
    {
        std::vector<RenderTextureId> unowned;
        for (const RenderTextureId id : alive)
        {
            if (!named.contains(id)) unowned.push_back(id);
        }
        return unowned;
    }
}
