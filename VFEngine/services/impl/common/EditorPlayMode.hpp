#pragma once

#include "../../events/EventDispatcher.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/project/FileOperationsEvents.hpp"
#include "../../events/scene/SceneSettingsEvents.hpp"
#include "../../events/terrain/TerrainAuthoringEvents.hpp"

#include <exception>

// States of the editor for a service that also runs without the one that answers: the Runtime and some tests have no
// editor mode, no scene persistence or no terrain. A state that nobody answers for is not there.
namespace services::internal
{
    template <typename TQuery>
    [[nodiscard]] bool isStateActive()
    {
        try
        {
            return events::EventDispatcher::instance().query(TQuery{});
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    [[nodiscard]] inline bool isEditorInPlayMode() { return isStateActive<events::editor::IsPlayModeQuery>(); }

    // Also true from Stop until the edited scene is back.
    [[nodiscard]] inline bool isSceneLoadPending() { return isStateActive<events::scene::IsSceneLoadPendingQuery>(); }

    // A terrain save or load runs.
    [[nodiscard]] inline bool isTerrainSaveLocked()
    {
        return isStateActive<events::terrainAuthoring::IsTerrainSaveLockedQuery>();
    }

    // The Create Terrain window builds a terrain in the background.
    [[nodiscard]] inline bool isTerrainCreationPending()
    {
        return isStateActive<events::terrainAuthoring::IsTerrainCreationPendingQuery>();
    }

    // Files are moved, copied or deleted, or what is loaded does not follow a move yet.
    [[nodiscard]] inline bool isFileOperationPending()
    {
        return isStateActive<events::fileops::IsFileOperationPendingQuery>();
    }
}
