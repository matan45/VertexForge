#pragma once

#include <cstdint>
#include <vector>

namespace render::shadow
{
    // VK-1981: the pages that this frame's render lists draw for good. A page stays dirty until the pass was recorded: when
    // the pass is skipped, the next frame lists the page again. Kept by light id, because the light buffer registers and
    // removes shadow lights between the lists and the pass.
    class ListedPages
    {
    private:
        struct Page
        {
            uint32_t lightEntityId;
            uint32_t index;
        };

        std::vector<Page> pages;

    public:
        void clear() { pages.clear(); }
        void add(uint32_t lightEntityId, uint32_t index) { pages.push_back({lightEntityId, index}); }

        // `lights` maps a light id to an object with `vsmPageDirty`.
        template <typename Lights>
        void markDrawn(Lights& lights)
        {
            for (const Page& page : pages)
            {
                const auto light = lights.find(page.lightEntityId);
                if (light != lights.end() && page.index < light->second.vsmPageDirty.size())
                    light->second.vsmPageDirty[page.index] = false;
            }
            pages.clear();
        }
    };
}
