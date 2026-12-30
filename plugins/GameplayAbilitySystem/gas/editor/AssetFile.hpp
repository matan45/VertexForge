#pragma once

// Gameplay Ability System (VK-816) — how the four authoring windows open and save their asset file, and the line
// they show about it.

#include "api/PluginContext.hpp"

#include <imgui.h>

#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

namespace gas::editorui
{
    struct FileStatus
    {
        std::string text;
        bool isProblem = false;
    };

    // `loaded`: whether the asset could be read. Otherwise the window shows a default one.
    inline FileStatus statusAfterOpen(const std::string& path, bool loaded)
    {
        if (loaded)
            return {};
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) && !ec)
            return {"(new — using default)"};
        return {"This file cannot be read: Save replaces it with the values below.", true};
    }

    // The asset files have always had Windows line ends.
    inline std::string withWindowsLineEnds(const std::string& text)
    {
        std::string result;
        result.reserve(text.size() + text.size() / 16);
        for (const char c : text)
        {
            if (c == '\n')
                result += '\r';
            result += c;
        }
        return result;
    }

    // When it fails, the old file is still whole.
    template <typename Asset, typename Spec>
    FileStatus saveAsset(plugin::PluginContext& context, const std::string& path, const Spec& spec)
    {
        std::string error;
        try
        {
            // dump() throws for text that is not valid UTF-8, before anything is written.
            if (context.writeFileAtomically(path, withWindowsLineEnds(Asset::toJson(spec).dump(4)), error))
                return {"Saved"};
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        context.logError("Cannot save '" + path + "': " + error);
        return {"Not saved: " + error, true};
    }

    inline void drawFileStatus(const FileStatus& status)
    {
        if (status.text.empty())
            return;
        if (status.isProblem)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.5f, 0.3f, 1.0f));
            ImGui::TextWrapped("%s", status.text.c_str());
            ImGui::PopStyleColor();
            return;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", status.text.c_str());
    }
}
