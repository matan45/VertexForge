#pragma once

namespace services
{
    class IVolumetricNavService
    {
    public:
        virtual ~IVolumetricNavService() = default;

        virtual void registerEventHandlers() = 0;

        // The "Volumetric" frame task, every frame (VK-1660): harvests finished bakes in every mode, moves the
        // agents by gameDelta (0 holds them: Edit, paused, frozen) and draws the debug overlay. realDelta counts a
        // shown path down, so it also disappears while the game is paused.
        virtual void update(float realDelta, float gameDelta) = 0;
    };
}
