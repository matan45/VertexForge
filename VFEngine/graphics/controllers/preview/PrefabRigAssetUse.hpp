#pragma once

// Header-only and without Vulkan, like PrefabRigOverlayGeometry.hpp, so the Tests project can run it.

#include "animator/AnimatorTypes.hpp"
#include "asset/AssetPathMatch.hpp"

#include <algorithm>
#include <string>

namespace controllers::prefabrig
{
    // Whether an animator plays the clip: in a state, in a blend tree or as a layer's direct clip.
    inline bool animatorPlaysClip(const animator::AnimatorData& data, const std::string& clipPath)
    {
        const auto isClip = [&clipPath](const asset::AssetRef& ref)
        {
            return ref.isValid() && asset::isSameAsset(ref.resolve(), clipPath);
        };
        const auto graphPlays = [&isClip](const animator::AnimatorGraph& graph)
        {
            return std::ranges::any_of(graph.states, [&isClip](const animator::AnimatorState& state)
            {
                return isClip(state.animationRef) ||
                       (state.blendTree &&
                        std::ranges::any_of(state.blendTree->entries, isClip, &animator::BlendTreeEntry::animationRef));
            });
        };

        return graphPlays(data.graph) ||
               std::ranges::any_of(data.layers, [&isClip, &graphPlays](const animator::AnimationLayerData& layer)
               {
                   return isClip(layer.directClipRef) || graphPlays(layer.graph);
               });
    }
}
