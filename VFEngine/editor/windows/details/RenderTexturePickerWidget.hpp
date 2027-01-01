#pragma once
#include "data/EntityHandle.hpp"
#include <string>
#include <vector>

namespace windows::details
{
    class RenderTexturePickerWidget
    {
    public:
        // Offers the entities that live where `edited` does: the scene, or the prefab that is open in a window.
        bool draw(const char* imguiId,
                  services::EntityHandle edited,
                  std::string& renderTextureSourceName,
                  services::EntityHandle& renderTextureSource,
                  services::ComponentTypeId filter = services::ComponentTypeId::RenderTexture,
                  const char* comboLabel = "RTT Source",
                  const char* tooltip = "Entity with RenderTextureComponent + CameraComponent.\n"
                                        "Displays camera feed during play mode.");

    private:
        void refresh(services::ComponentTypeId filter);
        void syncSelection(const std::string& currentName, services::EntityHandle current);

        std::vector<services::EntityHandle> candidates;
        std::vector<std::string> candidateNames;
        services::EntityHandle editedEntity;
        int selectedIdx = -1;
        bool needsRefresh = true;
    };
}
