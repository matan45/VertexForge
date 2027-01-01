#pragma once
#include <glm/glm.hpp>
#include <rendertexture/RenderTextureTypes.hpp>
#include "../../data/DTOs.hpp"
#include <cstdint>
#include <vector>

namespace services {

    class IRenderTextureProvider {
    public:
        virtual ~IRenderTextureProvider() = default;

        virtual rendertexture::RenderTextureId createRenderTexture(
            const rendertexture::RenderTextureDesc& desc) = 0;
        virtual void destroyRenderTexture(rendertexture::RenderTextureId id) = 0;

        virtual void updateCamera(rendertexture::RenderTextureId id,
            const glm::mat4& view, const glm::mat4& proj,
            const glm::vec3& pos, float nearPlane, float farPlane,
            uint32_t cullingMask = 0xFFFFFFFFu) = 0;

        virtual void renderAll(float deltaTime) = 0;
        // Every frame, after renderAll when that runs: the frame shows the latest image of each render texture.
        virtual void showLatestImages() = 0;
        virtual void* getTextureHandle(rendertexture::RenderTextureId id) const = 0;
        virtual uint32_t getWidth(rendertexture::RenderTextureId id) const = 0;
        virtual uint32_t getHeight(rendertexture::RenderTextureId id) const = 0;
        virtual bool isValid(rendertexture::RenderTextureId id) const = 0;

        virtual void resize(rendertexture::RenderTextureId id, uint32_t w, uint32_t h) = 0;
        virtual void setEnabled(rendertexture::RenderTextureId id, bool enabled) = 0;
        // Whether its entity is active in the scene. setEnabled is the switch of the scripts. A texture is drawn when
        // both are on and it has got a camera.
        virtual void setActive(rendertexture::RenderTextureId id, bool active) = 0;
        virtual void setUpdateMode(rendertexture::RenderTextureId id,
                                   rendertexture::UpdateMode mode) = 0;
        virtual void requestRender(rendertexture::RenderTextureId id) = 0;

        virtual std::vector<services::RenderTextureDebugInfo> getActiveRenderTextures() const = 0;

        // Lower renders first.
        virtual void setPriority(rendertexture::RenderTextureId id, uint32_t priority) = 0;
    };

}
