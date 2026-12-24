#pragma once

#include "UIRenderTypes.hpp"
#include "../../core/BindlessConstants.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace render::ui
{
    // An instance whose texture is an external one (a render texture or a plugin texture). Such a texture has one
    // bindless slot per swapchain image, so its slot is known only once the frame's image is acquired.
    struct ExternalInstanceRef
    {
        uint32_t instance = 0;
        std::string key;
    };

    // VK-1895: `prepared` with every external texture pointed at its slot for `imageIndex`. slotsOf(key) returns the
    // texture's slots, one per swapchain image, or nullptr when it is not registered. An instance without a slot for
    // this image gets no area, so it draws nothing, while the batches prepared around it stay valid. `prepared` is not
    // changed: the same list may be resolved again for another image.
    template <typename SlotsOf>
    void resolveExternalInstances(const std::vector<UIImageInstance>& prepared,
                                  const std::vector<ExternalInstanceRef>& refs, uint32_t imageIndex,
                                  SlotsOf&& slotsOf, std::vector<UIImageInstance>& resolved)
    {
        resolved = prepared;
        for (const ExternalInstanceRef& ref : refs)
        {
            UIImageInstance& instance = resolved[ref.instance];
            const std::vector<uint32_t>* slots = slotsOf(ref.key);
            const uint32_t slot = slots && imageIndex < slots->size() ? (*slots)[imageIndex]
                                                                      : core::INVALID_TEXTURE_INDEX;
            if (slot == core::INVALID_TEXTURE_INDEX)
            {
                instance.textureIndex = 0;
                instance.posAndSize.z = 0.0f;
                instance.posAndSize.w = 0.0f;
            }
            else
            {
                instance.textureIndex = slot;
            }
        }
    }
}
