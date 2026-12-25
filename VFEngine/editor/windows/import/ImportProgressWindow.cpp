#include "ImportProgressWindow.hpp"
#include "Import.hpp"
#include "../../fileops/ImportJobRunner.hpp"
#include "imgui.h"
#include <format>

namespace windows {

    namespace
    {
        std::string summaryOf(const std::vector<services::ImportResult>& results)
        {
            size_t imported = 0;
            size_t failed = 0;
            size_t cancelled = 0;
            for (const auto& result : results)
            {
                if (result.success)
                    ++imported;
                else if (result.errorMessage == controllers::kImportCancelled)
                    ++cancelled;
                else
                    ++failed;
            }

            std::string summary = std::format("{} asset(s) imported", imported);
            if (failed > 0)
                summary += std::format(", {} failed (see the Console)", failed);
            if (cancelled > 0)
                summary += std::format(", {} file(s) cancelled", cancelled);
            return summary;
        }
    }

    ImportProgressWindow::ImportProgressWindow()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        startToken = dispatcher.subscribe<events::resource::ImportStartedNotification>(
            [this](const events::resource::ImportStartedNotification&) {
                showWindow.store(true);
                currentProgress.store(0.0f);
                cancelling = false; // the button stopped the imports that ran then, not this one
                {
                    std::lock_guard<std::mutex> lock(fileMutex);
                    currentFile = "Starting...";
                }
            });

        progressToken = dispatcher.subscribe<events::resource::ImportProgressNotification>(
            [this](const events::resource::ImportProgressNotification& notif) {
                currentProgress.store(notif.progress);
                {
                    std::lock_guard<std::mutex> lock(fileMutex);
                    currentFile = notif.currentFile;
                }
            });

        completeToken = dispatcher.subscribe<events::resource::ImportCompletedNotification>(
            [this](const events::resource::ImportCompletedNotification& notif) {
                currentProgress.store(1.0f);
                {
                    std::lock_guard<std::mutex> lock(fileMutex);
                    currentFile = summaryOf(notif.results);
                }
            });
    }

    ImportProgressWindow::~ImportProgressWindow()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.unsubscribe(startToken);
        dispatcher.unsubscribe(progressToken);
        dispatcher.unsubscribe(completeToken);
    }

    void ImportProgressWindow::draw()
    {
        if (!showWindow.load()) return;

        bool windowOpen = true;
        float progress = currentProgress.load();

        // Not from the progress: every finished file of a batch reports 1.0.
        const bool running = ImportJobRunner::instance().isBusy() || controllers::Import::isImporting();
        if (!running)
            cancelling = false;

        // Use fixed window size to prevent resize when Close button appears
        ImGui::SetNextWindowSize(ImVec2(400, 150), ImGuiCond_Always);

        ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize;
        if (ImGui::Begin("Importing...", running ? nullptr : &windowOpen, flags)) {
            // Get current file name thread-safely
            std::string fileName;
            {
                std::lock_guard<std::mutex> lock(fileMutex);
                fileName = currentFile;
            }
            
            if (running)
                ImGui::Text("Current: %s", fileName.c_str());
            else
                ImGui::TextUnformatted(fileName.c_str());
            ImGui::Spacing();
            
            ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f));

            ImGui::Spacing();
            
            ImGui::Separator();
            if (running) {
                // The window shows every running import, the AI agent's included, and stops them all.
                ImGui::BeginDisabled(cancelling);
                if (ImGui::Button(cancelling ? "Cancelling..." : "Cancel", ImVec2(-1.0f, 0.0f))) {
                    controllers::Import::requestCancel();
                    cancelling = true;
                }
                ImGui::EndDisabled();
            }
            else if (ImGui::Button("Close", ImVec2(-1.0f, 0.0f))) {
                windowOpen = false;
            }
        }
        ImGui::End();

        // Update window visibility if closed
        if (!windowOpen) {
            showWindow.store(false);
        }
    }
}
