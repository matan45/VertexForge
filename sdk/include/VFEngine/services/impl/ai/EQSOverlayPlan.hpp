#pragma once

#include "../../providers/render/DebugDrawBudget.hpp"
#include <cstddef>
#include <cstdint>

namespace services
{
    // VK-1806: how the EQS debug overlay marks its candidates. A sphere costs
    // DebugDrawBudget::kVerticesPerSphere line vertices, so a query at its candidate cap (eqs::kMaxCandidates)
    // drawn as spheres exceeded the whole debug-draw budget every frame. A large overlay marks its candidates
    // with crosses (DebugDrawBudget::kVerticesPerCross) instead. The best marker is a sphere in both plans.
    enum class EQSOverlayMarker : std::uint8_t
    {
        Sphere, // one sphere per candidate
        Cross   // three axis-aligned segments per candidate
    };

    // The EQS overlay's share of the debug-draw budget: half of it, so the other overlays (navmesh, volumes,
    // script draws) keep room in the same frame.
    inline constexpr std::size_t kEQSOverlayVertexShare = DebugDrawBudget::kMaxLineVertices / 2;

    // Spheres while the candidates plus the best marker fit the overlay's share as spheres:
    //   (candidateCount + 1) * kVerticesPerSphere <= kEQSOverlayVertexShare
    // written as a division so that no candidate count can wrap the product.
    [[nodiscard]] constexpr EQSOverlayMarker planEQSOverlayMarker(std::size_t candidateCount) noexcept
    {
        return candidateCount < kEQSOverlayVertexShare / DebugDrawBudget::kVerticesPerSphere
                   ? EQSOverlayMarker::Sphere
                   : EQSOverlayMarker::Cross;
    }
}
