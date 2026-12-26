#pragma once

#include "components/Components.hpp"
#include "rendertexture/RenderTextureTypes.hpp"
#include <entt/entt.hpp>

namespace render::mesh
{
    // VK-1418: the render texture a material's albedo slot shows, or INVALID_RENDER_TEXTURE_ID.
    // Only the albedo slot can hold one; any other key is left over from an older scene.
    // A render texture has an id only while the game plays.
    inline rendertexture::RenderTextureId boundAlbedoRenderTexture(const entt::registry& registry,
                                                                   const components::MaterialComponent& material)
    {
        const auto binding = material.renderTextureSlotBindings.find("albedo");
        if (binding == material.renderTextureSlotBindings.end())
            return rendertexture::INVALID_RENDER_TEXTURE_ID;

        const entt::entity source = binding->second.source;
        if (source == entt::null || !registry.valid(source))
            return rendertexture::INVALID_RENDER_TEXTURE_ID;

        const auto* renderTexture = registry.try_get<components::RenderTextureComponent>(source);
        return renderTexture ? renderTexture->textureId : rendertexture::INVALID_RENDER_TEXTURE_ID;
    }
}
