#pragma once

#include <cstdint>
#include <optional>

namespace services
{
    // The overdraw view is one of the renderer's view modes, so the renderer's mode says whether it is on (VK-1989).
    // This only remembers the mode it replaced.
    class OverdrawView
    {
    public:
        static constexpr uint32_t viewMode = 20; // mesh_shader_gpudriven.glsl, mesh_terrain.glsl

        static constexpr bool isOn(uint32_t currentMode) noexcept { return currentMode == viewMode; }

        // The view mode to set, or nullopt when the view is already as wanted.
        std::optional<uint32_t> switchTo(bool show, uint32_t currentMode) noexcept
        {
            if (show == isOn(currentMode))
                return std::nullopt;
            if (!show)
                return replacedMode;
            replacedMode = currentMode;
            return viewMode;
        }

    private:
        uint32_t replacedMode = 0;
    };
}
