#include "AnimationDebugWindow.hpp"
#include "events/EventDispatcher.hpp"
#include "events/animation/AnimationBudgetEvents.hpp"
#include "imgui.h"
#include "print/Log.hpp"
#include <stdexcept>

namespace windows
{
    void AnimationDebugWindow::draw()
    {
        if (!visible) return;

        refreshTimer += ImGui::GetIO().DeltaTime;
        if (refreshTimer >= REFRESH_INTERVAL)
        {
            refreshData();
            refreshTimer = 0.0f;
        }

        ImGui::SetNextWindowSize(ImVec2(420, 300), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Animation Debug Stats", &visible))
        {
            // Every playing animator on screen is counted in exactly one LOD; paused ones in none. The
            // counts are those of the last Play frame.
            const uint32_t onScreen =
                stats.lodCounts[0] + stats.lodCounts[1] + stats.lodCounts[2] + stats.lodCounts[3];
            ImGui::Text("Total Animators: %u", stats.totalAnimators);
            ImGui::Text("On Screen: %u", onScreen);
            ImGui::Text("Off Screen: %u", stats.culledEntities);

            ImGui::Spacing();
            ImGui::Separator();

            // LOD distribution
            ImGui::Text("LOD Distribution:");
            ImGui::Text("  LOD 0 (posed every %u frame(s)): %u", stats.lodIntervals[0], stats.lodCounts[0]);
            ImGui::Text("  LOD 1 (posed every %u frame(s)): %u", stats.lodIntervals[1], stats.lodCounts[1]);
            ImGui::Text("  LOD 2 (posed every %u frame(s)): %u", stats.lodIntervals[2], stats.lodCounts[2]);
            ImGui::Text("  LOD 3 (posed once, then held): %u", stats.lodCounts[3]);
        }
        ImGui::End();
    }

    void AnimationDebugWindow::refreshData()
    {
        try
        {
            auto& dispatcher = events::EventDispatcher::instance();
            services::events::animation::GetAnimationBudgetStatsQuery query;
            auto result = dispatcher.query(query);

            stats.totalAnimators = result.totalAnimators;
            stats.culledEntities = result.culledEntities;
            for (int i = 0; i < 4; ++i)
                stats.lodCounts[i] = result.lodCounts[i];

            const auto lod = dispatcher.query(services::events::animation::GetAnimationLODConfigQuery{});
            stats.lodIntervals[0] = lod.lod0Interval;
            stats.lodIntervals[1] = lod.lod1Interval;
            stats.lodIntervals[2] = lod.lod2Interval;
        }
        catch (const std::exception& e)
        {
            vfLogError("AnimationDebugWindow: Failed to refresh budget stats: {}", e.what());
        }
    }
}
