#pragma once
#include "data/EntityHandle.hpp"
#include "../world/WorldClosePrompt.hpp"

namespace windows::details {

    class WorldSectorDrawer {
    public:
        void draw(services::EntityHandle handle);

    private:
        WorldClosePrompt worldClose;
    };

}
