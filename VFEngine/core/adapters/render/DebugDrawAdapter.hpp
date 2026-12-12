#pragma once

#include "../../services/providers/render/IDebugDrawProvider.hpp"
#include "../../services/providers/render/DebugDrawBudget.hpp"
#include "../../graphics/render/tools/ImmediateDebugTypes.hpp"
#include <glm/glm.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace core
{
    class DebugDrawAdapter : public services::IDebugDrawProvider
    {
    private:
        // VK-1660: lines arrive from several frame tasks and stages (Navmesh and Volumetric workers,
        // the WorldSector exclusive stage, script natives), so every access holds this mutex.
        mutable std::mutex mutex;
        render::mesh::ImmediateDebugDrawList drawList;
        std::atomic<bool> enabled{true};
        // VK-1806: admits or drops each primitive whole and reports an overflow once per episode, not once
        // per frame. Guarded by `mutex`. The budget and the primitive sizes live in DebugDrawBudget.hpp.
        services::DebugDrawBudget budget;

        // Caller holds `mutex`. True when the whole primitive fits this frame's budget; the first drop of an
        // overflow episode is logged.
        bool admitPrimitive(std::size_t primitiveVertices);

        // Caller holds `mutex` and has admitted the primitive this line belongs to.
        void addLine(const glm::vec3& start, const glm::vec3& end, const glm::vec4& color);

    public:
        DebugDrawAdapter() = default;
        ~DebugDrawAdapter() override = default;

        void drawLine(const glm::vec3& start, const glm::vec3& end, const glm::vec4& color) override;
        void drawRay(const glm::vec3& origin, const glm::vec3& direction, float length, const glm::vec4& color) override;
        void drawBox(const glm::vec3& center, const glm::vec3& halfExtents, const glm::vec4& color) override;
        void drawSphere(const glm::vec3& center, float radius, const glm::vec4& color) override;

        void setEnabled(bool value) override { enabled = value; }
        bool isEnabled() const override { return enabled; }

        render::mesh::ImmediateDebugDrawList consumeDrawList() override;
    };
}
