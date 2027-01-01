#pragma once

#include "data/WorldInspectionData.hpp"

#include <optional>
#include <string>

namespace windows
{
    // Closing a world takes the entities of its unloaded sectors out of the scene, so every button for it asks here.
    class WorldClosePrompt
    {
    public:
        void request(); // closes the world at once when everything is saved and in memory
        void draw();    // every frame, with the same ImGui IDs

    private:
        std::optional<services::WorldCloseCheck> pending;
        std::string worldPath; // the world that the question is about
        bool openModal = false;
    };
}
