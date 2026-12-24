#pragma once

#include "providers/animation/IAnimationPreviewProvider.hpp"
#include "animator/SocketTypes.hpp"
#include <vector>
#include <string>
#include <unordered_map>

namespace windows::animation
{
    // The rotation field of every socket editor, in the Euler angles entity transforms and animation_list_sockets use.
    // True when the user changed it.
    bool drawSocketRotation(const char* label, glm::quat& rotation);

    class AnimationSocketPanel
    {
    private:
        int selectedSocketIndex = -1;
        char newSocketName[128] = "";
        glm::vec3 newSocketEulerDeg{0.0f}; // working-copy rotation (euler degrees) for socket creation
        bool saveSuccess = false;
        float saveMessageTimer = 0.0f;
        
    public:
        // savedSockets: the sockets as the mesh file has them; the save button updates them.
        bool draw(std::vector<animator::SocketDefinition>& sockets,
                  std::vector<animator::SocketDefinition>& savedSockets,
                  int& selectedChannel,
                  const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                  const std::unordered_map<std::string, size_t>& boneNameToIndex,
                  bool& showSocketVisualization,
                  const std::string& meshPath = "");

    private:
        void drawSocketList(std::vector<animator::SocketDefinition>& sockets, int& selectedSocket);
        bool drawSocketEditor(animator::SocketDefinition& socket,
                              const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                              const std::unordered_map<std::string, size_t>& boneNameToIndex);
        bool drawNewSocketCreation(std::vector<animator::SocketDefinition>& sockets,
                                   const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                                   const std::unordered_map<std::string, size_t>& boneNameToIndex,
                                   int selectedChannel);
        void drawSaveButton(const std::vector<animator::SocketDefinition>& sockets,
                            std::vector<animator::SocketDefinition>& savedSockets,
                            const std::string& meshPath);
    };
}
