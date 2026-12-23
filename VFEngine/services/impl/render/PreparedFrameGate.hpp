#pragma once
#include <utility>

namespace services
{
    /// VK-1673: one CPU-side preparation (main thread) allows one GPU render (render thread). A frame the render
    /// thread skipped (minimized window, swapchain out of date) stays prepared and is replaced by the next one; a
    /// second render without a new preparation is refused. Not synchronized: the frame handoff
    /// (FrameSynchronizer::endFrame / beginFrame) orders the two threads.
    class PreparedFrameGate
    {
    private:
        bool prepared = false;

    public:
        void markPrepared() { prepared = true; }

        [[nodiscard]] bool consume() { return std::exchange(prepared, false); }
    };
}
