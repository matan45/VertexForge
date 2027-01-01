#pragma once
#include "../../services/providers/render/IRenderTextureProvider.hpp"
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace controllers
{
    class OffScreen;
    class RenderTextureController;
}

namespace render
{
    class RenderPassHandler;
}

namespace core
{
    class RenderTextureAdapter : public services::IRenderTextureProvider
    {
    private:
        std::unordered_map<rendertexture::RenderTextureId,
            std::unique_ptr<::controllers::RenderTextureController>> controllers;
        rendertexture::RenderTextureId nextId = 1;

        // The textures the last renderAll() submitted. A controller cannot tell: it keeps the result of its own
        // last render, however long ago that was.
        std::vector<rendertexture::RenderTextureId> submittedLastFrame;

        ::controllers::OffScreen* mainOffScreen = nullptr;

        // Also guards `submittedLastFrame`.
        // Serializes mutation of `controllers` (create/destroy/resize from the main thread on
        // play-mode transitions and user resize) against iteration on the render thread inside
        // renderAll() and showLatestImages(). Without this, Stop-button → exitPlayMode →
        // destroyRenderTexture can erase an entry while the render thread holds a raw
        // RenderTextureController* in its local toRender/enabled vectors → UAF.
        mutable std::mutex controllersMutex;

    public:
        explicit RenderTextureAdapter(::controllers::OffScreen* offScreen);
        ~RenderTextureAdapter() noexcept override;

        RenderTextureAdapter(const RenderTextureAdapter&) = delete;
        RenderTextureAdapter& operator=(const RenderTextureAdapter&) = delete;

        rendertexture::RenderTextureId createRenderTexture(
            const rendertexture::RenderTextureDesc& desc) override;
        void destroyRenderTexture(rendertexture::RenderTextureId id) override;

        void updateCamera(rendertexture::RenderTextureId id,
            const glm::mat4& view, const glm::mat4& proj,
            const glm::vec3& pos, float nearPlane, float farPlane,
            uint32_t cullingMask = 0xFFFFFFFFu) override;

        void renderAll(float deltaTime) override;
        void showLatestImages() override;
        void* getTextureHandle(rendertexture::RenderTextureId id) const override;
        uint32_t getWidth(rendertexture::RenderTextureId id) const override;
        uint32_t getHeight(rendertexture::RenderTextureId id) const override;
        bool isValid(rendertexture::RenderTextureId id) const override;

        void resize(rendertexture::RenderTextureId id, uint32_t w, uint32_t h) override;
        void setEnabled(rendertexture::RenderTextureId id, bool enabled) override;
        void setActive(rendertexture::RenderTextureId id, bool active) override;
        void setUpdateMode(rendertexture::RenderTextureId id,
                           rendertexture::UpdateMode mode) override;
        void requestRender(rendertexture::RenderTextureId id) override;

        std::vector<services::RenderTextureDebugInfo> getActiveRenderTextures() const override;
        void setPriority(rendertexture::RenderTextureId id, uint32_t priority) override;

    private:
        ::controllers::RenderTextureController* getController(rendertexture::RenderTextureId id) const;
        render::RenderPassHandler* getMainRenderPassHandler() const;

        // Drops the descriptors UI images, billboards and mesh materials show this texture through. Only after the
        // controller's cleanUp or resize, which wait for the GPU: a frame in flight may still use them.
        void releaseDescriptors(rendertexture::RenderTextureId id);
    };
}
