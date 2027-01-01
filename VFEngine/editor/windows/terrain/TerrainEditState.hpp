#pragma once
#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include <string>

namespace windows
{
    // Why the terrain and its plants cannot be edited, saved or replaced now, for a tooltip. Empty when they can.
    [[nodiscard]] inline std::string terrainEditBlocker()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        if (dispatcher.query(events::editor::IsPlayModeQuery{}))
            return "Stop Play first";
        if (dispatcher.query(events::terrainAuthoring::IsTerrainSaveLockedQuery{}))
            return "Wait until the terrain has been saved";
        return {};
    }
}
