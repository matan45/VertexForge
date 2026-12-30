#pragma once

#include "../../../core/GraphicsConstants.hpp"
#include <cstdint>
#include <deque>
#include <utility>

namespace render::gpudriven
{
    // Holds back what submitted frames, or the render-texture pre-pass of this frame, may still name (VK-1926). A
    // value is handed out by the (MAX_FRAMES_IN_FLIGHT + 1)th scene update after hold(): by then the last frame that
    // used it was waited for. RenderTextureSlots counts the same way.
    template <typename T>
    class SceneUpdateDelay
    {
    private:
        struct Held
        {
            T value;
            uint64_t readyAt = 0;
        };

        std::deque<Held> held; // oldest first
        uint64_t updates = 0;

    public:
        void hold(T value) { held.push_back({std::move(value), updates + ::core::MAX_FRAMES_IN_FLIGHT + 1}); }

        // Once per scene update, before anything asks for a new value. ready(T&) for each value that is due.
        template <typename Ready>
        void onSceneUpdate(const Ready& ready)
        {
            ++updates;
            while (!held.empty() && held.front().readyAt <= updates)
            {
                ready(held.front().value);
                held.pop_front();
            }
        }

        // The device is idle and the owner goes away.
        template <typename Ready>
        void releaseAll(const Ready& ready)
        {
            for (Held& entry : held) ready(entry.value);
            held.clear();
        }
    };
}
