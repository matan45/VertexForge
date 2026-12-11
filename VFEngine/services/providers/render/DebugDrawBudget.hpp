#pragma once

#include <cstddef>
#include <cstdint>

namespace services
{
    // VK-1806: the immediate debug-draw budget. core::DebugDrawAdapter enforces it, and an overlay that can
    // grow large plans against it (services/impl/ai/EQSOverlayPlan.hpp). Header-only, no logging and no
    // locking, so the rules are unit-tested without Core (test_debug_draw_budget).
    //
    // Two rules:
    //  - a primitive is admitted or dropped WHOLE, so a sphere is never half drawn;
    //  - an overflow is reported once per EPISODE, not once per frame: an overlay that overflows every
    //    frame used to log the same warning every frame.
    //
    // One tracker serves one draw list. The caller serializes admit() and endFrame() (the adapter holds its
    // mutex).
    class DebugDrawBudget
    {
    public:
        // Line-list vertices one frame may hold (64K segments).
        static constexpr std::size_t kMaxLineVertices = 128 * 1024;

        static constexpr std::size_t kVerticesPerLine = 2;

        // A box is its 12 edges.
        static constexpr std::size_t kBoxLines = 12;
        static constexpr std::size_t kVerticesPerBox = kBoxLines * kVerticesPerLine;

        // A sphere is kSphereCircles circles (the XY, XZ and YZ planes) of kSphereSegments segments each.
        static constexpr std::size_t kSphereSegments = 32;
        static constexpr std::size_t kSphereCircles = 3;
        static constexpr std::size_t kVerticesPerSphere = kSphereCircles * kSphereSegments * kVerticesPerLine;

        // A cross marker is three axis-aligned segments through one point, sent as three lines: the cheap
        // stand-in for a sphere when an overlay has too many markers for spheres.
        static constexpr std::size_t kCrossLines = 3;
        static constexpr std::size_t kVerticesPerCross = kCrossLines * kVerticesPerLine;

        enum class Admission : std::uint8_t
        {
            Draw,       // the whole primitive fits: append it
            Drop,       // it does not fit: append nothing
            DropAndWarn // as Drop, and it is the first drop of an overflow episode: log it once
        };

        // Decides for one whole primitive of `primitiveVertices` when the frame's list already holds
        // `usedVertices`. A primitive that exactly fills the budget is drawn. A drop does not close the
        // frame: a smaller primitive that still fits is admitted afterwards.
        [[nodiscard]] constexpr Admission admit(std::size_t usedVertices, std::size_t primitiveVertices) noexcept
        {
            // usedVertices + primitiveVertices <= kMaxLineVertices, written so that no argument can wrap
            // the sum.
            const bool fits = primitiveVertices <= kMaxLineVertices
                              && usedVertices <= kMaxLineVertices - primitiveVertices;
            if (fits)
                return Admission::Draw;

            droppedThisFrame = true;
            if (episodeOpen)
                return Admission::Drop;

            episodeOpen = true;
            return Admission::DropAndWarn;
        }

        // Ends the frame (its list was consumed). The episode stays open while consecutive frames keep
        // dropping and closes only after a frame that dropped nothing; the next drop then warns again.
        constexpr void endFrame() noexcept
        {
            if (!droppedThisFrame)
                episodeOpen = false;
            droppedThisFrame = false;
        }

    private:
        bool episodeOpen = false;      // a warning went out and no frame without drops has ended since
        bool droppedThisFrame = false; // admit() refused a primitive since the last endFrame()
    };
}
