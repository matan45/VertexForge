#pragma once

#include "imguiHandler/ImguiWindow.hpp"
#include "../preview/PreviewWindowChrome.hpp"
#include "AnimationInfoPanel.hpp"
#include "AnimationViewport.hpp"
#include "AnimationTimelinePanel.hpp"
#include "AnimationSkeletonPanel.hpp"
#include "AnimationPhysicsPanel.hpp"
#include "AnimationSocketPanel.hpp"
#include "AnimationIKChainPanel.hpp"
#include "resource/Types.hpp"
#include "events/EventTypes.hpp"
#include "providers/PreviewInstanceId.hpp"
#include "providers/animation/IAnimationPreviewProvider.hpp"
#include "types/PhysicsAnimationTypes.hpp"
#include <string>
#include <vector>
#include <future>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace editor { class OrbitCamera; }

namespace windows
{
    class AnimationPreviewWindow : public controllers::imguiHandler::ImguiWindow
    {
    public:
        explicit AnimationPreviewWindow(const std::string& filePath);
        ~AnimationPreviewWindow() override;

        void draw() override;
        bool shouldClose() const override { return !isOpen; }

    private:
        void startAsyncLoad();
        void updateAsyncLoading();
        void initPreviewRenderer();
        void cleanUpPreviewRenderer();
        void loadAnimationForPreview();
        void reloadMeshForPreview();
        void updateBoneTransformsFromService();
        void buildBoneHierarchyMaps();
        void updatePlayback(float deltaTime);

        services::PreviewInstanceId getPreviewInstanceId() const
        {
            return services::PreviewInstanceId(const_cast<AnimationPreviewWindow*>(this));
        }

    private:
        std::string animationPath;
        std::string windowTitle;

        resource::AnimationData animationData;
        std::future<std::shared_ptr<resource::AnimationData>> loadFuture;
        std::atomic<bool> loadingInProgress{false};
        std::string loadingStatus = "Starting...";

        // VK-1898: the open window follows a reimport of its clip and of the picked mesh.
        events::SubscriptionToken assetReloadToken;
        bool clipReloadRequested = false;
        bool meshReloadRequested = false;

        std::unique_ptr<editor::OrbitCamera> camera;
        bool previewInitialized = false;
        bool previewCleanedUp = false;
        bool isDraggingPreview = false;
        bool isDraggingPan = false;
        editor::preview::PreviewEnvironment environment;

        float lastFrameTime = 0.0f;
        int currentFrame = 0;
        int firstFrame = 0;
        bool sequencerExpanded = true;
        int selectedChannel = -1;

        std::vector<services::EvaluatedBoneInfo> evaluatedBones;
        std::unordered_map<std::string, size_t> boneNameToIndex;
        std::unordered_map<int32_t, std::vector<size_t>> boneChildrenMap;

        bool isOpen = true;
        bool needsInit = true;

        editor::preview::WindowMaximizer maximizer;
        ImVec2 initialSize{0.0f, 0.0f};
        bool sizeSaved = false;

        bool showBoneVisualization = true;

        animation::AnimationInfoPanel::State panelState;
        animation::AnimationInfoPanel infoPanel;
        animation::AnimationViewport viewport;
        animation::AnimationTimelinePanel timelinePanel;
        animation::AnimationSkeletonPanel skeletonPanel;
        animation::AnimationPhysicsPanel physicsPanel;
        animation::AnimationSocketPanel socketPanel;

        types::PhysicsAnimationConfig physicsConfig;
        bool showPhysicsPanel = false;
        bool showSocketPanel = false;
        bool showColliderOverlay = true;
        bool showSocketVisualization = true;
        std::string physicsConfigPath;

        // Each of the three edited lists has a copy of what the file holds: edits that are not saved yet survive a reimport.
        std::vector<animator::SocketDefinition> socketDefinitions;
        std::vector<animator::SocketDefinition> savedSockets;
        glm::mat4 globalInverseTransform{1.0f}; // of the previewed mesh; the socket drawing needs it
        std::vector<animator::AnimationEvent> animationEvents;
        std::vector<animator::AnimationEvent> savedEvents;
        std::string lastLoadedMeshPath;  // Track mesh changes to reload sockets and IK chains
        void loadAuthoredDataFromMesh(bool keepUnsavedEdits);

        animation::AnimationIKChainPanel ikChainPanel;
        std::vector<animator::ik::IKChainConfig> ikChainConfigs;
        std::vector<animator::ik::IKChainConfig> savedIKChains;
        bool showIKChainPanel = false;
        bool showIKChainVisualization = true;

        void buildMappedBoneNames();
        std::unordered_set<std::string> mappedBoneNames;
    };
}
