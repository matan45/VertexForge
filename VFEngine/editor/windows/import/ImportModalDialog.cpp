#include "ImportModalDialog.hpp"
#include "ImportOptionsWidgets.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "files/FileUtils.hpp"
#include "Import.hpp"
#include "config/Config.hpp"
#include <resource/AssetTypes.hpp>
#include <imgui.h>
#include <algorithm>
#include <thread>

namespace windows
{
    void ImportModalDialog::openImportDialog()
    {
        // Filter list comes from the importer registry, so plugin-registered
        // formats appear automatically alongside the built-ins.
        std::vector<std::pair<std::string, std::string>> categories; // displayName -> "*.a;*.b"
        for (const auto& format : controllers::Import::supportedFormats())
        {
            auto category = std::find_if(categories.begin(), categories.end(),
                                         [&](const auto& c) { return c.first == format.displayName; });
            if (category == categories.end())
            {
                categories.emplace_back(format.displayName, "");
                category = std::prev(categories.end());
            }

            for (const auto& ext : format.extensions)
            {
                std::string pattern = "*." + ext;
                if (category->second.find(pattern) != std::string::npos)
                    continue;
                if (!category->second.empty())
                    category->second += ";";
                category->second += pattern;
            }
        }

        std::vector<std::pair<std::wstring, std::wstring>> fileTypes;
        fileTypes.reserve(categories.size());
        for (const auto& [displayName, patterns] : categories)
        {
            std::wstring wName(displayName.begin(), displayName.end());
            std::wstring wPatterns(patterns.begin(), patterns.end());
            fileTypes.emplace_back(wName + L" (" + wPatterns + L")", wPatterns);
        }

        files = fileDialog.multiSelectFileDialog(fileTypes);
        if (!files.empty())
        {
            customOptions.clear();
            openModal = true;
        }
    }

    void ImportModalDialog::drawCustomOptions(size_t fileIndex)
    {
        std::string extension = files::FileUtils::getFileExtension(files[fileIndex]);
        if (!extension.empty() && extension.front() == '.')
            extension.erase(0, 1);

        auto optionDescs = controllers::Import::optionsForExtension(extension);
        if (optionDescs.empty())
            return;

        ImGui::Indent();
        importui::drawImportOptions(optionDescs, customOptions[fileIndex]);
        ImGui::Unindent();
    }

    void ImportModalDialog::draw()
    {
        if (openModal)
        {
            ImGui::OpenPopup("Import Files");
        }

        auto& dispatcher = events::EventDispatcher::instance();

        // Check if the popup modal is open
        if (ImGui::BeginPopupModal("Import Files", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            std::vector<services::ImportFileRequest> requests;
            requests.reserve(files.size());
            isFlip.resize(files.size(), false);
            customOptions.resize(files.size());

            ImGui::Text("Files Dropped:");
            for (size_t i = 0; i < files.size(); i++)
            {
                ImGui::PushID(files[i].c_str());
                ImGui::BulletText("%s", files[i].c_str());

                if (files::FileUtils::isHDRFile(files[i]))
                {
                    bool flip = isFlip[i];
                    ImGui::Checkbox("Flip Vertically", &flip);
                    isFlip[i] = flip;
                }

                drawCustomOptions(i);

                services::ImportFileRequest request;
                request.path = files[i];
                request.flipVertically = isFlip[i];
                requests.push_back(request);

                ImGui::PopID();
            }

            // Texture compression settings (shown once for all texture/HDR files)
            bool hasTextureFiles = false;
            for (const auto& f : files)
            {
                if (files::FileUtils::isTextureFile(f) || files::FileUtils::isHDRFile(f))
                {
                    hasTextureFiles = true;
                    break;
                }
            }

            if (hasTextureFiles)
            {
                ImGui::Separator();
                ImGui::Text("Texture Compression:");
                ImGui::Indent();

                const char* modeNames[] = {"Uncompressed", "BC (BC7/BC6H)"};
                int modeIndex = static_cast<int>(compressionMode);
                if (ImGui::Combo("Compression Mode", &modeIndex, modeNames, IM_ARRAYSIZE(modeNames)))
                {
                    compressionMode = static_cast<importConfig::TextureCompressionMode>(modeIndex);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("BC: Desktop standard (4-8x smaller)");

                if (compressionMode != importConfig::TextureCompressionMode::Uncompressed)
                {
                    const char* qualityNames[] = {"Fast", "Balanced", "Quality"};
                    int qualityIndex = static_cast<int>(compressionQuality);
                    if (ImGui::Combo("Compression Quality", &qualityIndex, qualityNames, IM_ARRAYSIZE(qualityNames)))
                    {
                        compressionQuality = static_cast<importConfig::TextureCompressionQuality>(qualityIndex);
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Higher quality = slower import, better visual fidelity");
                }

                ImGui::Unindent();
            }

            // Audio compression settings (shown once for all audio files)
            bool hasAudioFiles = false;
            for (const auto& f : files)
            {
                if (files::FileUtils::isAudioFile(f))
                {
                    hasAudioFiles = true;
                    break;
                }
            }

            if (hasAudioFiles)
            {
                ImGui::Separator();
                ImGui::Text("Audio Compression:");
                ImGui::Indent();

                const char* qualityNames[] = {"Low (~80kbps)", "Medium (~128kbps)", "High (~192kbps)", "Lossless (PCM)"};
                int qualityIndex = static_cast<int>(audioQuality);
                if (ImGui::Combo("Audio Quality", &qualityIndex, qualityNames, IM_ARRAYSIZE(qualityNames)))
                {
                    audioQuality = static_cast<importConfig::AudioCompressionQuality>(qualityIndex);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Vorbis compression quality. Lossless stores raw PCM (no compression)");

                const char* loadTypeNames[] = {"Auto", "Decompress on Load", "Streaming"};
                int loadTypeIndex = static_cast<int>(audioLoadType);
                if (ImGui::Combo("Load Type", &loadTypeIndex, loadTypeNames, IM_ARRAYSIZE(loadTypeNames)))
                {
                    audioLoadType = static_cast<importConfig::AudioLoadType>(loadTypeIndex);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Auto: short audio (<10s) decompresses on load for low latency; long audio streams from disk");

                ImGui::Checkbox("Force Mono", &audioForceMono);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Downmix to mono at import. Required for 3D spatialization (OpenAL only spatializes mono) and halves the stored data");

                ImGui::Unindent();
            }

            if (ImGui::Button("Continue"))
            {
                // Convert to Import controller format
                std::vector<importConfig::ImportFiles> importFiles;
                std::vector<std::string> filePaths;
                for (size_t i = 0; i < requests.size(); ++i)
                {
                    const auto& req = requests[i];
                    importConfig::ImportConfig config;
                    config.isImageFlipVertically = req.flipVertically;
                    config.compressionMode = compressionMode;
                    config.compressionQuality = compressionQuality;
                    config.audioConfig.quality = audioQuality;
                    config.audioConfig.loadType = audioLoadType;
                    config.audioConfig.forceMono = audioForceMono;
                    config.customOptions = customOptions[i];
                    importFiles.emplace_back(req.path, config);
                    filePaths.push_back(req.path);
                }

                events::resource::ImportStartedNotification startNotif;
                startNotif.files = filePaths;
                dispatcher.publish(startNotif);

                // Reset cancellation flag before starting import
                controllers::Import::resetCancellation();

                // Run import in background thread to not block UI
                std::thread([importFiles = std::move(importFiles)]()
                {
                    auto& dispatcher = events::EventDispatcher::instance();

                    auto progressCallback = [&dispatcher](std::string_view currentFile,
                                                          uint32_t /*fileIndex*/,
                                                          uint32_t /*totalFiles*/,
                                                          float fileProgress)
                    {
                        events::resource::ImportProgressNotification progressNotif;
                        progressNotif.currentFile = std::string(currentFile);
                        progressNotif.progress = fileProgress;
                        dispatcher.publish(progressNotif);
                    };

                    auto result = controllers::Import::importFiles(importFiles, progressCallback);

                    events::resource::ImportCompletedNotification completeNotif;
                    for (const auto& fileResult : result.fileResults)
                    {
                        services::ImportResult res;
                        res.sourcePath = fileResult.sourcePath;
                        res.outputPath = fileResult.outputPath;
                        res.assetType = fileResult.assetType;
                        res.success = fileResult.success;
                        res.errorMessage = fileResult.errorMessage;
                        completeNotif.results.push_back(res);
                    }
                    dispatcher.publish(completeNotif);
                }).detach();

                ImGui::CloseCurrentPopup();
                openModal = false;
            }

            ImGui::SameLine();
            ImGui::SetCursorPosX(
                ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("Close").x - ImGui::GetStyle().FramePadding.x * 2);

            if (ImGui::Button("Close"))
            {
                ImGui::CloseCurrentPopup();
                openModal = false;
            }

            ImGui::EndPopup();
        }
    }
}
