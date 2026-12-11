#include "DebugDrawAdapter.hpp"
#include <glm/gtc/constants.hpp>
#include <cmath>
#include <cstddef>

#include "print/Log.hpp"
namespace core
{
    // VK-1806: every draw call admits its WHOLE primitive once and then appends all of its lines, so a
    // primitive that does not fit is left out entirely (the per-line check used to leave the sphere that
    // crossed the limit half drawn). The vertex count given here must equal what the call appends.
    bool DebugDrawAdapter::admitPrimitive(std::size_t primitiveVertices)
    {
        using Admission = services::DebugDrawBudget::Admission;

        const Admission admission = budget.admit(drawList.lineVertices.size(), primitiveVertices);
        if (admission == Admission::Draw)
            return true;

        // Once per overflow episode: the tracker reports DropAndWarn again only after a frame that
        // dropped nothing.
        if (admission == Admission::DropAndWarn)
        {
            vfLogWarning("Debug draw budget exceeded ({} vertices). Primitives that do not fit are dropped until the overlay shrinks.",
                         services::DebugDrawBudget::kMaxLineVertices);
        }
        return false;
    }

    void DebugDrawAdapter::addLine(const glm::vec3& start, const glm::vec3& end, const glm::vec4& color)
    {
        drawList.lineVertices.push_back({start, color});
        drawList.lineVertices.push_back({end, color});
    }

    void DebugDrawAdapter::drawLine(const glm::vec3& start, const glm::vec3& end, const glm::vec4& color)
    {
        if (!enabled) return;
        std::lock_guard lock(mutex);
        if (!admitPrimitive(services::DebugDrawBudget::kVerticesPerLine)) return;
        addLine(start, end, color);
    }

    void DebugDrawAdapter::drawRay(const glm::vec3& origin, const glm::vec3& direction, float length, const glm::vec4& color)
    {
        if (!enabled) return;
        std::lock_guard lock(mutex);
        if (!admitPrimitive(services::DebugDrawBudget::kVerticesPerLine)) return;
        addLine(origin, origin + direction * length, color);
    }

    void DebugDrawAdapter::drawBox(const glm::vec3& center, const glm::vec3& halfExtents, const glm::vec4& color)
    {
        if (!enabled) return;
        std::lock_guard lock(mutex);
        if (!admitPrimitive(services::DebugDrawBudget::kVerticesPerBox)) return;

        const glm::vec3 h = halfExtents;
        // 8 corners
        const glm::vec3 corners[8] = {
            center + glm::vec3(-h.x, -h.y, -h.z),
            center + glm::vec3( h.x, -h.y, -h.z),
            center + glm::vec3( h.x,  h.y, -h.z),
            center + glm::vec3(-h.x,  h.y, -h.z),
            center + glm::vec3(-h.x, -h.y,  h.z),
            center + glm::vec3( h.x, -h.y,  h.z),
            center + glm::vec3( h.x,  h.y,  h.z),
            center + glm::vec3(-h.x,  h.y,  h.z),
        };

        // 12 edges (DebugDrawBudget::kBoxLines)
        // Bottom face
        addLine(corners[0], corners[1], color);
        addLine(corners[1], corners[2], color);
        addLine(corners[2], corners[3], color);
        addLine(corners[3], corners[0], color);
        // Top face
        addLine(corners[4], corners[5], color);
        addLine(corners[5], corners[6], color);
        addLine(corners[6], corners[7], color);
        addLine(corners[7], corners[4], color);
        // Vertical edges
        addLine(corners[0], corners[4], color);
        addLine(corners[1], corners[5], color);
        addLine(corners[2], corners[6], color);
        addLine(corners[3], corners[7], color);
    }

    void DebugDrawAdapter::drawSphere(const glm::vec3& center, float radius, const glm::vec4& color)
    {
        if (!enabled) return;
        std::lock_guard lock(mutex);
        if (!admitPrimitive(services::DebugDrawBudget::kVerticesPerSphere)) return;

        constexpr int segments = static_cast<int>(services::DebugDrawBudget::kSphereSegments);
        constexpr float step = glm::two_pi<float>() / static_cast<float>(segments);

        // Draw 3 circles (XY, XZ, YZ planes): DebugDrawBudget::kSphereCircles lines per segment
        for (int i = 0; i < segments; ++i)
        {
            float a0 = static_cast<float>(i) * step;
            float a1 = static_cast<float>(i + 1) * step;
            float c0 = std::cos(a0) * radius;
            float s0 = std::sin(a0) * radius;
            float c1 = std::cos(a1) * radius;
            float s1 = std::sin(a1) * radius;

            // XY plane
            addLine(center + glm::vec3(c0, s0, 0.0f), center + glm::vec3(c1, s1, 0.0f), color);
            // XZ plane
            addLine(center + glm::vec3(c0, 0.0f, s0), center + glm::vec3(c1, 0.0f, s1), color);
            // YZ plane
            addLine(center + glm::vec3(0.0f, c0, s0), center + glm::vec3(0.0f, c1, s1), color);
        }
    }

    render::mesh::ImmediateDebugDrawList DebugDrawAdapter::consumeDrawList()
    {
        std::lock_guard lock(mutex);
        render::mesh::ImmediateDebugDrawList result = std::move(drawList);
        drawList = render::mesh::ImmediateDebugDrawList{};
        // VK-1806: once per frame (the bootstrap frame callbacks). It no longer re-arms the warning by
        // itself: only a frame that dropped nothing does.
        budget.endFrame();
        return result;
    }
}
