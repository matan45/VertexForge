#include "WorldClosePrompt.hpp"

#include "events/EventDispatcher.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <imgui.h>

#include <utility>

namespace
{
    std::string openWorldPath()
    {
        return events::EventDispatcher::instance().query(events::world::GetWorldFileStatusQuery{}).filePath;
    }
}

namespace windows
{
    void WorldClosePrompt::request()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        services::WorldCloseCheck check = dispatcher.query(events::world::GetWorldCloseCheckQuery{});
        if (check.refusal.empty() && !check.unsavedEdits && check.entitiesOnlyInFiles == 0)
        {
            dispatcher.execute(events::world::ClearWorldCommand{});
            return;
        }
        pending = std::move(check);
        worldPath = openWorldPath();
        openModal = true;
    }

    void WorldClosePrompt::draw()
    {
        if (openModal)
        {
            ImGui::OpenPopup("Clear World?");
            openModal = false;
        }

        if (!ImGui::BeginPopupModal("Clear World?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            return;

        // An auto-resizing window has no width of its own for the text to wrap at.
        ImGui::PushTextWrapPos(460.0f);
        // Without the button: a scene or an MCP tool may have opened another world behind the question.
        bool close = !pending || openWorldPath() != worldPath;
        if (!close && !pending->refusal.empty())
        {
            ImGui::TextWrapped("The world cannot be closed now: %s. Try again when that is done.",
                               pending->refusal.c_str());
            ImGui::Spacing();
            close = ImGui::Button("OK", ImVec2(110, 0));
        }
        else if (!close)
        {
            if (pending->entitiesOnlyInFiles > 0)
            {
                ImGui::TextWrapped("Entities that are only in the sector files, and leave the scene: %u. Entities in "
                                   "memory, which stay in it: %u.",
                                   pending->entitiesOnlyInFiles, pending->entitiesKept);
                ImGui::TextWrapped("To keep all of them in the scene, use \"Convert to Flat...\" in the World Sectors "
                                   "window instead.");
            }
            if (pending->unsavedEdits)
            {
                ImGui::TextWrapped("The world has unsaved edits. What is in memory stays in the scene with them, but the "
                                   "world's files do not get them. \"Save World\" writes them first.");
            }
            ImGui::TextWrapped("No file is deleted: \"Load World...\" opens the world again.");
            ImGui::Spacing();
            if (ImGui::Button("Clear World", ImVec2(110, 0)))
            {
                events::EventDispatcher::instance().execute(events::world::ClearWorldCommand{});
                close = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(110, 0)))
                close = true;
        }
        ImGui::PopTextWrapPos();

        if (close)
        {
            pending.reset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}
