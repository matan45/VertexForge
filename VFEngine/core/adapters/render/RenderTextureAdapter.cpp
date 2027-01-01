#include "RenderTextureAdapter.hpp"
#include "../../graphics/controllers/RenderTextureController.hpp"
#include "../../graphics/render/RenderPassHandler.hpp"
#include "../../graphics/core/RenderManager.hpp"
#include "../../graphics/render/OffScreenViewPort.hpp"
#include "../../graphics/render/gpudriven/GPUDrivenRenderer.hpp"
#include "../../controllers/OffScreen.hpp"
#include <algorithm>
#include <cassert>
#include <string>
#include <vector>

namespace core
{
    RenderTextureAdapter::RenderTextureAdapter(::controllers::OffScreen* offScreen)
        : mainOffScreen(offScreen)
    {
    }

    RenderTextureAdapter::~RenderTextureAdapter() noexcept = default;

    ::controllers::RenderTextureController* RenderTextureAdapter::getController(
        rendertexture::RenderTextureId id) const
    {
        auto it = controllers.find(id);
        return (it != controllers.end()) ? it->second.get() : nullptr;
    }

    render::RenderPassHandler* RenderTextureAdapter::getMainRenderPassHandler() const
    {
        if (!mainOffScreen)
            return nullptr;
        return mainOffScreen->getRenderPassHandler();
    }

    void RenderTextureAdapter::releaseDescriptors(rendertexture::RenderTextureId id)
    {
        auto* passHandler = getMainRenderPassHandler();
        if (!passHandler)
            return;

        passHandler->unregisterExternalTexture(rendertexture::textureKey(id));
        if (auto* gpu = passHandler->getGPUDrivenRenderer())
        {
            gpu->releaseRenderTexture(id);
        }
    }

    rendertexture::RenderTextureId RenderTextureAdapter::createRenderTexture(
        const rendertexture::RenderTextureDesc& desc)
    {
        rendertexture::RenderTextureId id = nextId++;
        assert(nextId != 0 && "RenderTextureId overflow — 4 billion create/destroy cycles exceeded");

        auto controller = std::make_unique<::controllers::RenderTextureController>();
        controller->init(desc);
        controller->setTextureKey(rendertexture::textureKey(id));

        std::lock_guard lock(controllersMutex);
        controllers[id] = std::move(controller);
        return id;
    }

    void RenderTextureAdapter::destroyRenderTexture(rendertexture::RenderTextureId id)
    {
        std::lock_guard lock(controllersMutex);

        auto it = controllers.find(id);
        if (it == controllers.end())
            return;

        // cleanUp() goes first: it waits for the GPU, and a frame in flight may still use the descriptor sets and
        // bindless slots dropped below. They point at destroyed views only until this function returns; nothing
        // records in between.
        if (it->second)
        {
            it->second->cleanUp();
            releaseDescriptors(id);
        }
        controllers.erase(it);
    }

    void RenderTextureAdapter::updateCamera(rendertexture::RenderTextureId id,
        const glm::mat4& view, const glm::mat4& proj,
        const glm::vec3& pos, float nearPlane, float farPlane, uint32_t cullingMask)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->updateCamera(view, proj, pos, nearPlane, farPlane, cullingMask);
        }
    }

    void RenderTextureAdapter::renderAll(float deltaTime)
    {
        auto* passHandler = getMainRenderPassHandler();
        if (!passHandler)
        {
            return;
        }

        // Hold the mutex for the full body: the local `drawn`/`toRender` vectors hold raw
        // RenderTextureController* into the map's owned unique_ptrs, and we call render() on
        // each. render() submits and does not wait for that submission, only for the texture's
        // last one into the same image. If we released the lock between snapshot and
        // use, the main thread could destroy a controller (Stop button → exitPlayMode →
        // destroyRenderTexture) and leave us dereferencing freed memory. Mutator contention is
        // limited to play-mode transitions and explicit resize/setEnabled calls — those will
        // block until the current renderAll frame finishes, which is acceptable.
        std::lock_guard lock(controllersMutex);
        submittedLastFrame.clear();

        std::vector<std::pair<rendertexture::RenderTextureId, ::controllers::RenderTextureController*>> drawn;
        std::vector<std::pair<rendertexture::RenderTextureId, ::controllers::RenderTextureController*>> toRender;
        drawn.reserve(controllers.size());

        for (auto& [id, ctrl] : controllers)
        {
            if (ctrl && ctrl->isDrawn())
            {
                drawn.emplace_back(id, ctrl.get());

                if (ctrl->shouldRenderThisFrame(deltaTime))
                {
                    toRender.emplace_back(id, ctrl.get());
                }
            }
        }

        // Every camera that is drawn, also between two renders (FixedInterval), or its terrain tiles and texture mips
        // would leave and come back with each render.
        if (mainOffScreen)
        {
            mainOffScreen->clearOtherViews();
            for (auto& [id, ctrl] : drawn)
            {
                mainOffScreen->addOtherView(ctrl->getViewMatrix(), ctrl->getProjectionMatrix(),
                                            ctrl->getCameraPosition(), ctrl->getHeight(), ctrl->getCullingMask());
            }
        }

        std::sort(toRender.begin(), toRender.end(),
            [](const auto& a, const auto& b)
            {
                // Equal priorities: by id, or the order would be the map's.
                return a.second->getPriority() != b.second->getPriority()
                           ? a.second->getPriority() < b.second->getPriority()
                           : a.first < b.first;
            });

        for (auto& [id, ctrl] : toRender)
        {
            ctrl->render(passHandler);
            if (ctrl->didSubmitLastRender())
            {
                submittedLastFrame.push_back(id);
                render::OffScreenViewPort::addPendingRenderWait({
                    ctrl->getLastRenderCompleteSemaphore(),
                    vk::PipelineStageFlagBits::eFragmentShader,
                    0
                });
            }
        }
    }

    void RenderTextureAdapter::showLatestImages()
    {
        auto* passHandler = getMainRenderPassHandler();
        if (!passHandler)
            return;

        auto* gpu = passHandler->getGPUDrivenRenderer();
        const uint32_t imageIndex = ::core::RenderManager::getImageIndex();

        std::lock_guard lock(controllersMutex);

        // Not only the enabled ones: a disabled texture keeps its last image.
        for (const auto& [id, ctrl] : controllers)
        {
            if (!ctrl || (!ctrl->isEnabled() && !ctrl->hasRendered()))
                continue;

            const auto view = ctrl->getLatestImageView();
            const auto sampler = ctrl->getTextureSampler();
            if (!view || !sampler)
                continue;

            // UI images and billboards have a slot per swapchain image. Only the main view draws them, and
            // RenderManager waited for the last frame that used this image, so its slot is idle. Before the first
            // render they show the clear colour.
            passHandler->registerExternalTexture(ctrl->getTextureKey(), imageIndex, view, sampler);
            // A mesh keeps its material's own texture until then. The render-texture passes sample the materials
            // too: their slots are never repointed.
            if (gpu && ctrl->hasRendered())
            {
                gpu->showRenderTexture(id, view, sampler);
            }
        }
    }

    void* RenderTextureAdapter::getTextureHandle(rendertexture::RenderTextureId id) const
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        return controller ? controller->getLastRenderedHandle() : nullptr;
    }

    uint32_t RenderTextureAdapter::getWidth(rendertexture::RenderTextureId id) const
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        return controller ? controller->getWidth() : 0;
    }

    uint32_t RenderTextureAdapter::getHeight(rendertexture::RenderTextureId id) const
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        return controller ? controller->getHeight() : 0;
    }

    bool RenderTextureAdapter::isValid(rendertexture::RenderTextureId id) const
    {
        std::lock_guard lock(controllersMutex);
        return getController(id) != nullptr;
    }

    void RenderTextureAdapter::resize(rendertexture::RenderTextureId id, uint32_t w, uint32_t h)
    {
        std::lock_guard lock(controllersMutex);

        auto* controller = getController(id);
        if (!controller || (w == controller->getWidth() && h == controller->getHeight()))
            return;

        // resize() goes first: it waits for the GPU before it frees the old images, and a frame in flight may still use
        // the descriptor sets and bindless slots dropped below. They point at the old, freed views, so they must go too:
        // showLatestImages registers the new views. When it throws, nothing was freed and they stay.
        controller->resize(w, h);
        releaseDescriptors(id);
    }

    void RenderTextureAdapter::setEnabled(rendertexture::RenderTextureId id, bool enabled)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->setEnabled(enabled);
        }
    }

    void RenderTextureAdapter::setActive(rendertexture::RenderTextureId id, bool active)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->setActive(active);
        }
    }

    void RenderTextureAdapter::setUpdateMode(rendertexture::RenderTextureId id,
                                              rendertexture::UpdateMode mode)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->setUpdateMode(mode);
        }
    }

    void RenderTextureAdapter::setPriority(rendertexture::RenderTextureId id, uint32_t priority)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->setPriority(priority);
        }
    }

    void RenderTextureAdapter::requestRender(rendertexture::RenderTextureId id)
    {
        std::lock_guard lock(controllersMutex);
        auto* controller = getController(id);
        if (controller)
        {
            controller->requestRender();
        }
    }

    std::vector<services::RenderTextureDebugInfo> RenderTextureAdapter::getActiveRenderTextures() const
    {
        std::lock_guard lock(controllersMutex);

        std::vector<services::RenderTextureDebugInfo> result;
        result.reserve(controllers.size());

        for (const auto& [id, ctrl] : controllers)
        {
            if (!ctrl)
                continue;

            services::RenderTextureDebugInfo info;
            info.textureId = id;
            info.width = ctrl->getWidth();
            info.height = ctrl->getHeight();
            info.updateMode = static_cast<uint8_t>(ctrl->getUpdateMode());
            info.priority = ctrl->getPriority();
            info.enabled = ctrl->isEnabled();
            info.drawn = ctrl->isDrawn();
            info.hasRendered = ctrl->hasRendered();
            info.submittedLastFrame =
                std::find(submittedLastFrame.begin(), submittedLastFrame.end(), id) != submittedLastFrame.end();
            result.push_back(info);
        }

        // Sort as renderAll() does, so the returned order matches the render order.
        std::sort(result.begin(), result.end(),
            [](const services::RenderTextureDebugInfo& a, const services::RenderTextureDebugInfo& b)
            {
                return a.priority != b.priority ? a.priority < b.priority : a.textureId < b.textureId;
            });

        return result;
    }
}
