#pragma once
#include <rendertexture/RenderTextureTypes.hpp>
#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>
#include <memory>

namespace core
{
    class Device;
    class SwapChain;
}

namespace render
{
    class RenderTextureViewPort;
    class RenderPassHandler;
}

namespace controllers
{
    class RenderTextureController
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        std::unique_ptr<render::RenderTextureViewPort> viewport;
        rendertexture::RenderTextureDesc desc;

        glm::mat4 viewMatrix{1.0f};
        glm::mat4 projectionMatrix{1.0f};
        glm::vec3 cameraPosition{0.0f};
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
        uint32_t cullingMask = 0xFFFFFFFFu; // VK-1415: render-layer mask of this RTT's camera
        bool enabled = true;
        bool active = true;
        bool hasCamera = false; // the matrices above are a view of the whole scene until then
        bool renderRequested = false;
        float timeSinceLastRender = 0.0f;
        void* lastRenderedHandle = nullptr;
        bool rendered = false;
        std::string textureKey;

    public:
        RenderTextureController();
        ~RenderTextureController();

        RenderTextureController(const RenderTextureController&) = delete;
        RenderTextureController& operator=(const RenderTextureController&) = delete;

        void init(const rendertexture::RenderTextureDesc& desc);
        void cleanUp();

        void updateCamera(const glm::mat4& view, const glm::mat4& proj,
                          const glm::vec3& pos, float nearVal, float farVal,
                          uint32_t cullingMask = 0xFFFFFFFFu);

        void* render(render::RenderPassHandler* mainPassHandler);

        // Throws when the GPU has no room for the new images. Then nothing has changed.
        void resize(uint32_t w, uint32_t h);

        uint32_t getWidth() const { return desc.width; }
        uint32_t getHeight() const { return desc.height; }
        bool isEnabled() const { return enabled; }
        void setEnabled(bool e) { enabled = e; }
        void setActive(bool a) { active = a; }
        bool isDrawn() const { return enabled && active && hasCamera; }
        void setUpdateMode(rendertexture::UpdateMode mode) { desc.updateMode = mode; }
        rendertexture::UpdateMode getUpdateMode() const { return desc.updateMode; }
        void setPriority(uint32_t priority) { desc.priority = priority; }
        uint32_t getPriority() const { return desc.priority; }
        void* getLastRenderedHandle() const { return lastRenderedHandle; }
        // At least once at this size. The handle above cannot tell: it is ImGui's, and the Runtime has no ImGui.
        bool hasRendered() const { return rendered; }

        bool shouldRenderThisFrame(float deltaTime);

        // Flag a one-shot render for OnDemand mode (consumed after the next render).
        void requestRender() { renderRequested = true; }

        const glm::mat4& getViewMatrix() const { return viewMatrix; }
        const glm::mat4& getProjectionMatrix() const { return projectionMatrix; }
        const glm::vec3& getCameraPosition() const { return cameraPosition; }
        uint32_t getCullingMask() const { return cullingMask; }

        void setTextureKey(const std::string& key) { textureKey = key; }
        const std::string& getTextureKey() const { return textureKey; }

        // For the adapter's showLatestImages: the image rendered last, whichever frame that was (VK-1334).
        vk::ImageView getLatestImageView() const;
        vk::Sampler getTextureSampler() const;
        vk::Semaphore getLastRenderCompleteSemaphore() const;
        bool didSubmitLastRender() const;

    private:
        // All or nothing: a throw leaves nothing behind.
        std::unique_ptr<render::RenderTextureViewPort> makeViewport(uint32_t width, uint32_t height) const;
    };
}
