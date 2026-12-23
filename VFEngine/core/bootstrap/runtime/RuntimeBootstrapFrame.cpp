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

                // Forward the immediate debug draw data the previous frame collected. Before the frame's tasks:
                // after them the render thread is already drawing the scene (VK-1673), and this writes what it
                // reads. The lines still appear one frame later, as before.
                if (debugDrawAdapter)
                {
                    auto drawList = debugDrawAdapter->consumeDrawList();
                    offScreen->updateImmediateDebugDrawList(std::move(drawList));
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
        return coreInterface ? coreInterface->getRenderFn() : nullptr;
    }
}
