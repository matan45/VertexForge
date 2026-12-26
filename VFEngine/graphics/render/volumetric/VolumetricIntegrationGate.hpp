#pragma once

#include <cstdint>

namespace render::volumetric
{
    // VK-1805: decides whether the fog composite may run this frame.
    //
    // The composite blends `inScatter + sceneColor * transmittance` from the integrated froxel volume. It is a
    // frame-graph pass of its own, while the compute passes that fill the volume are recorded from the scene
    // pass, and those can be skipped (renderer not ready, a render-texture context, a pass that failed to
    // build). Compositing a volume that was not integrated for this frame applied either a never-written
    // volume (the whole viewport turned black) or the last one, frozen.
    //
    // VolumetricPipeline counts every complete integration in a serial that starts at 0 and is never reset.
    // The frame graph records the scene pass before the composite on one thread, so "the serial moved since
    // the last composite" means "the volume belongs to this frame".
    class VolumetricIntegrationGate
    {
    private:
        std::uint64_t lastCompositedSerial = 0;

    public:
        // True exactly once per integration. Serial 0 is "never integrated", so a fresh pipeline is skipped.
        [[nodiscard]] bool shouldComposite(std::uint64_t integratedSerial) noexcept
        {
            if (integratedSerial == lastCompositedSerial)
                return false;
            lastCompositedSerial = integratedSerial;
            return true;
        }
    };
}
