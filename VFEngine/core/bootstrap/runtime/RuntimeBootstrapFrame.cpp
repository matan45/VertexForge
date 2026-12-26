#include "RuntimeBootstrap.hpp"
#include "../../controllers/CoreInterface.hpp"
#include "../../controllers/OffScreen.hpp"
#include "../../adapters/audio/AudioAdapter.hpp"
#include "../../adapters/render/DebugDrawAdapter.hpp"
#include "../../adapters/scripting/NativeAPIRegistry.hpp"

namespace core
{
    void RuntimeBootstrap::setFrameCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            // Wrap the callback to also update audio each frame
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
                if (cb)
                {
                    cb();
                }
            });
        }
    }

    void RuntimeBootstrap::setPostUpdateCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            coreInterface->setPostUpdateCallback(std::move(callback));
        }
    }

    void RuntimeBootstrap::setPreRenderCallback(std::function<void()> callback)
    {
        if (coreInterface)
        {
            coreInterface->setPreRenderCallback(std::move(callback));
        }
    }

    std::function<void()> RuntimeBootstrap::getSceneGraphUpdateFn() const
    {
        return coreInterface ? coreInterface->getSceneGraphUpdateFn() : nullptr;
    }

    std::function<void()> RuntimeBootstrap::getRenderFn() const
    {
        auto renderFn = coreInterface ? coreInterface->getRenderFn() : nullptr;
        if (!renderFn)
        {
            return nullptr;
        }

        // VK-1891: as in EditorBootstrap::getRenderFn. The debug lines go out just before the render thread is
        // woken, so they appear in the frame that drew them.
        return [this, renderFn = std::move(renderFn)]()
        {
            if (debugDrawAdapter && offScreen)
            {
                offScreen->updateImmediateDebugDrawList(debugDrawAdapter->consumeDrawList());
            }
            renderFn();
        };
    }
}
