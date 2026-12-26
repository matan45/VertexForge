#pragma once

#include <cstdint>

namespace render::volumetric
{
    // VK-1805: which fog compute path a GPU-driven compute dispatch takes.
    enum class FogComputeMode : std::uint8_t
    {
        None,         // fog is off, or this is a render-texture pre-pass
        WithGeometry, // the regular path: culling and the shadow passes ran first
        FogOnly       // nothing to cull or shadow: only the light data the inject pass reads is prepared
    };

    struct FogComputePlan
    {
        FogComputeMode mode = FogComputeMode::None;
        // False when the sun's shadow map was not rendered this frame. The inject pass then leaves the sun
        // unshadowed instead of sampling pages that are stale or were never written.
        bool sunShadowsValid = false;

        bool operator==(const FogComputePlan&) const = default;
    };

    // `hasGeometry`: the frame has mesh objects or terrain tiles, so the culling and shadow passes run.
    //
    // A frame without geometry used to skip the fog compute altogether, while the composite still ran. Now it
    // integrates the volume from the lights alone; with no geometry there is no shadow caster, so an
    // unshadowed sun is also the physically right answer.
    //
    // A render-texture pre-pass never integrates: it shares the main camera's buffer, so it re-integrated the
    // main view's volume and swapped the temporal history a second time in the same frame.
    [[nodiscard]] constexpr FogComputePlan planFogCompute(bool fogEnabled, bool hasGeometry,
                                                          bool inRenderTextureContext) noexcept
    {
        if (!fogEnabled || inRenderTextureContext)
            return {FogComputeMode::None, false};
        if (hasGeometry)
            return {FogComputeMode::WithGeometry, true};
        return {FogComputeMode::FogOnly, false};
    }
}
