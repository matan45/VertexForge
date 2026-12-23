#pragma once
#include "../../interfaces/render/IRenderService.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../events/project/SceneEvents.hpp"
#include "../../providers/render/IOffScreenProvider.hpp"
#include "../../providers/render/IPostProcessProvider.hpp"
#include "PreparedFrameGate.hpp"
#include <functional>

namespace services {

    class RuntimeRenderServiceImpl : public IRenderService {
    private:
        IOffScreenProvider* offScreenProvider;
        IPostProcessProvider* postProcessProvider;
        std::optional<std::string> currentIBLPath;
        uint32_t viewportWidth = 0;
        uint32_t viewportHeight = 0;
        uint64_t frameCounter = 0;
        std::function<void()> preOffscreenRenderCallback;
        // VK-1673: opened by prepareViewport (main thread), taken by renderPreparedViewport (render thread).
        // The frame handoff orders the two, like lastViewportHandle.
        PreparedFrameGate preparedFrame;
        ViewportTextureHandle lastViewportHandle;

        events::SubscriptionToken meshDataChangedToken;
        events::SubscriptionToken projectLoadedToken;
        events::SubscriptionToken projectConfigUpdatedToken;
        events::SubscriptionToken projectClosedToken;
    public:
        explicit RuntimeRenderServiceImpl(IOffScreenProvider* offScreenProvider,
                                         IPostProcessProvider* postProcessProvider);
        ~RuntimeRenderServiceImpl() override;

        void registerEventHandlers() override;
        
        // The last rendered viewport. Never prepares or renders anything (VK-1673).
        ViewportTextureHandle getViewportTexture() override;

        // VK-1673: main thread, once per frame, before the render handoff: this frame's CPU-side scene data.
        void prepareViewport();
        // VK-1673: render thread (RenderManager's preRenderCallback), after the swapchain image was acquired, so
        // the scene is rendered into the images of the index that is presented. Renders a prepared frame once.
        void renderPreparedViewport();
        void resizeViewport(uint32_t width, uint32_t height) override;
        void getViewportSize(uint32_t& width, uint32_t& height) const override;
        
        bool setIBL(const std::string& hdrPath) override;
        void updateIBLCamera(const glm::mat4& view, const glm::mat4& projection) override;
        void removeIBL() override;
        bool hasIBL() const override;
        std::optional<std::string> getIBLPath() const override;

        bool isReady() const override;
        uint64_t getFrameNumber() const override;
        void setPreOffscreenRenderCallback(std::function<void()> callback);

    private:
        std::string loadMesh(const std::string& meshPath);
        void updateMeshCamera(const glm::mat4& view, const glm::mat4& projection,
                              const glm::vec3& cameraPos, float time = 0.0f);
        bool isMeshLoaded(const std::string& meshPath) const;
        void prepareCameras();
        std::optional<MeshBoundingBox> getMeshBoundingBox(const std::string& meshPath) const;
        void prepareFrameMeshes();
        void prepareFrameText();
        void prepareSceneData();
        void prepareFrameUIImages();
    };

}
