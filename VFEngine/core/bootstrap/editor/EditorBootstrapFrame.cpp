#include "EditorBootstrap.hpp"
#include "../../controllers/CoreInterface.hpp"
#include "../../controllers/OffScreen.hpp"
#include "../../adapters/audio/AudioAdapter.hpp"
#include "../../adapters/render/MeshPreviewAdapter.hpp"
#include "../../adapters/render/EditorTextureAdapter.hpp"
#include "../../adapters/render/ThumbnailRenderAdapter.hpp"
#include "../../adapters/render/DebugDrawAdapter.hpp"
#include "../../adapters/scripting/NativeAPIRegistry.hpp"

namespace core
{
    void EditorBootstrap::setFrameCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            // Wrap the callback to also update audio and async loading each frame
            coreInterface->setFrameCallback([this, cb = std::move(callback)]()
            {
                // Reset per-frame rate limiters for script API
                NativeAPIRegistry::beginFrame();

                // VK-1673: what plugins queued for a frame that was never rendered
                if (offScreen)
                {
                    offScreen->dropUnrenderedCustomDraws();
                }

                if (audioAdapter)
                {
                    audioAdapter->update();
                }

                if (meshPreviewAdapter)
                {
                    meshPreviewAdapter->processAsyncLoading();
                }

                if (textureAdapter)
                {
                    textureAdapter->processAsyncLoading();
                }

                if (thumbnailRenderAdapter)
                {
                    thumbnailRenderAdapter->process();
                }
                if (cb)
                {
                    cb();
                }
            });
        }
    }

    void EditorBootstrap::setPostUpdateCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            coreInterface->setPostUpdateCallback(std::move(callback));
        }
    }

    std::function<void()> EditorBootstrap::getSceneGraphUpdateFn() const
    {
        return coreInterface ? coreInterface->getSceneGraphUpdateFn() : nullptr;
    }

    std::function<void()> EditorBootstrap::getImguiDrawFn() const
    {
        return coreInterface ? coreInterface->getImguiDrawFn() : nullptr;
    }

    std::function<void()> EditorBootstrap::getRenderFn() const
    {
        auto renderFn = coreInterface ? coreInterface->getRenderFn() : nullptr;
        if (!renderFn)
        {
            return nullptr;
        }

        // VK-1891: the debug lines are handed over inside the "Render" task, just before it wakes the render
        // thread: every task that draws lines has finished and nothing reads the vertex buffers yet. After the
        // frame callback, where this used to be, the render thread is already recording them.
        return [this, renderFn = std::move(renderFn)]()
        {
            if (debugDrawAdapter && offScreen)
            {
                offScreen->updateImmediateDebugDrawList(debugDrawAdapter->consumeDrawList());
            }
            renderFn();
        };
    }

    void EditorBootstrap::setPreRenderCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            coreInterface->setPreRenderCallback(std::move(callback));
        }
    }

    void EditorBootstrap::stopRenderThread()
    {
        if (coreInterface)
        {
            coreInterface->stopRenderThread();
        }
    }
}
