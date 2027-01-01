#include "print/Log.hpp"
#include "ContentBrowserModals.hpp"
#include "imgui.h"
#include "string/StringUtil.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/SceneEvents.hpp"
#include "events/project/FileOperationsEvents.hpp"
#include "events/asset/AssetDatabaseEvents.hpp"
#include "../scene/FolderStructureWindow.hpp"
#include "../import/ImportOptionsWidgets.hpp"
#include "../../fileops/AsyncFileOperations.hpp"
#include "launch/ProjectPathRules.hpp"
#include <asset/AssetTypeRegistry.hpp>
#include <algorithm>
#include <map>

namespace
{
    std::string toClipboardPath(const fs::path& path)
    {
        std::error_code ec;
        fs::path fullPath = fs::weakly_canonical(path, ec);
        if (ec)
        {
            ec.clear();
            fullPath = fs::absolute(path, ec);
            if (ec)
                fullPath = path;
        }

        return StringUtil::wstringToUtf8(fullPath.wstring());
    }
}

namespace windows
{
    ContentBrowserModals::ContentBrowserModals(RefreshCallback onRefresh)
        : refreshCallback(std::move(onRefresh))
    {
    }

    void ContentBrowserModals::setClipboardCallbacks(ClipboardCallback onCut, ClipboardCallback onCopy,
                                                     PasteCallback onPaste, std::function<bool()> hasClipboardItems)
    {
        cutCallback = std::move(onCut);
        copyCallback = std::move(onCopy);
        pasteCallback = std::move(onPaste);
        hasClipboardItemsCallback = std::move(hasClipboardItems);
    }

    void ContentBrowserModals::setSelectionProvider(std::function<std::vector<std::string>()> provider)
    {
        selectionProvider = std::move(provider);
    }

    void ContentBrowserModals::setImportInFlightProvider(std::function<bool()> provider)
    {
        importInFlightProvider = std::move(provider);
    }

    void ContentBrowserModals::triggerSavePrefabModal(const services::EntityHandle& entity)
    {
        pendingSavePrefabEntity = entity;
        showSavePrefabModal = true;
    }

    void ContentBrowserModals::triggerDeleteModal()
    {
        deleteTargets = selectionProvider ? selectionProvider() : std::vector<std::string>{};
        showDeleteConfirmModal = true;
        deleteDependentsChecked = false;
        deleteDependents.clear();
    }

    void ContentBrowserModals::showError(const std::string& title, const std::string& message,
                                         const std::vector<std::string>& details)
    {
        errorTitle = title;
        errorMessage = message;
        errorDetails = details;
        showErrorModal = true;
    }

    void ContentBrowserModals::showResult(const std::string& title, const std::string& message,
                                          const std::vector<std::string>& details)
    {
        resultTitle = title;
        resultMessage = message;
        resultDetails = details;
        showResultModal = true;
    }

    void ContentBrowserModals::processModals(const fs::path& currentPath, const fs::path& selectedFile)
    {
        if (showCreateFolderModal)
            ImGui::OpenPopup("Create New Folder");
        drawCreateFolderModal(currentPath);

        if (showCreateMaterialModal)
            ImGui::OpenPopup("Create New Material");
        drawCreateMaterialModal(currentPath);

        if (showCreateToonProfileModal)
            ImGui::OpenPopup("Create New Toon Profile");
        drawCreateToonProfileModal(currentPath);

        if (showCreateAnimatorModal)
            ImGui::OpenPopup("Create New Animator");
        drawCreateAnimatorModal(currentPath);

        if (showCreateVFXModal)
            ImGui::OpenPopup("Create New VFX");
        drawCreateVFXModal(currentPath);

        if (showCreateVFXSequenceModal)
            ImGui::OpenPopup("Create New VFX Sequence");
        drawCreateVFXSequenceModal(currentPath);

        if (showCreateTerrainMaterialModal)
            ImGui::OpenPopup("Create New Terrain Material");
        drawCreateTerrainMaterialModal(currentPath);

        if (showCreateBehaviorTreeModal)
            ImGui::OpenPopup("Create New Behavior Tree");
        drawCreateBehaviorTreeModal(currentPath);

        if (showCreateThemeModal)
            ImGui::OpenPopup("Create New UI Theme");
        drawCreateThemeModal(currentPath);

        if (showCreatePluginAssetModal)
            ImGui::OpenPopup("Create Plugin Asset");
        drawCreatePluginAssetModal(currentPath);

        if (showSavePrefabModal)
            ImGui::OpenPopup("Save Prefab");
        drawSavePrefabModal(currentPath);

        if (showRenameFileModal)
            ImGui::OpenPopup("Rename File");
        drawRenameModal(selectedFile);

        if (showDeleteConfirmModal)
            ImGui::OpenPopup("Delete File?");
        drawDeleteModal();

        if (showReferencesModal)
            ImGui::OpenPopup("Asset References");
        drawReferencesModal();

        if (showDependenciesModal)
            ImGui::OpenPopup("Asset Dependencies");
        drawDependenciesModal();

        if (showErrorModal)
            ImGui::OpenPopup("Error##FileOpsError");
        drawErrorModal();

        if (showResultModal)
            ImGui::OpenPopup("Regenerate Metadata##RegenMetaResult");
        drawResultModal();

        if (showReimportModal)
            ImGui::OpenPopup("Reimport Asset");
        drawReimportModal();
    }

    void ContentBrowserModals::drawContextMenu(const Asset* selectedAsset)
    {
        if (ImGui::BeginPopupContextWindow())
        {
            if (ImGui::MenuItem("Create New Folder"))
            {
                showCreateFolderModal = true;
                newFolderName.clear();
            }
            if (ImGui::BeginMenu("Create"))
            {
                if (ImGui::MenuItem("Material"))
                {
                    showCreateMaterialModal = true;
                    newMaterialName.clear();
                }
                if (ImGui::MenuItem("Toon Profile")) // VK-1493
                {
                    showCreateToonProfileModal = true;
                    newToonProfileName.clear();
                }
                if (ImGui::MenuItem("Animator"))
                {
                    showCreateAnimatorModal = true;
                    newAnimatorName.clear();
                }
                if (ImGui::MenuItem("VFX"))
                {
                    showCreateVFXModal = true;
                    newVFXName.clear();
                }
                if (ImGui::MenuItem("VFX Sequence"))
                {
                    showCreateVFXSequenceModal = true;
                    newVFXSequenceName.clear();
                }
                if (ImGui::MenuItem("Terrain Material"))
                {
                    showCreateTerrainMaterialModal = true;
                    newTerrainMaterialName.clear();
                }
                if (ImGui::MenuItem("Behavior Tree"))
                {
                    showCreateBehaviorTreeModal = true;
                    newBehaviorTreeName.clear();
                }
                if (ImGui::MenuItem("UI Theme"))
                {
                    showCreateThemeModal = true;
                    newThemeName.clear();
                }

                // VK-1449: plugin-registered asset types, grouped by their
                // plugin-provided category, using plugin-provided display names.
                auto pluginTypes = asset::AssetTypeRegistry::instance().allPluginTypes();
                std::map<std::string, std::vector<const asset::AssetTypeRecord*>> byCategory;
                for (const auto& rec : pluginTypes)
                    if (rec.createMenuEntry && !rec.extensions.empty())
                        byCategory[rec.category.empty() ? "Plugin Assets" : rec.category].push_back(&rec);
                if (!byCategory.empty())
                {
                    ImGui::Separator();
                    for (const auto& [cat, recs] : byCategory)
                    {
                        if (ImGui::BeginMenu(cat.c_str()))
                        {
                            for (const auto* rec : recs)
                            {
                                const std::string label = rec->displayName.empty() ? rec->typeId : rec->displayName;
                                if (ImGui::MenuItem(label.c_str()))
                                {
                                    showCreatePluginAssetModal = true;
                                    newPluginAssetName.clear();
                                    pendingPluginAssetExt = rec->extensions.front();
                                    pendingPluginAssetTemplate = rec->defaultTemplate;
                                    pendingPluginAssetLabel = label;
                                }
                            }
                            ImGui::EndMenu();
                        }
                    }
                }
                ImGui::EndMenu();
            }

            ImGui::Separator();

            bool hasSelection = selectedAsset != nullptr && !selectedAsset->path.empty();
            fs::path selectedFile = hasSelection ? fs::path(selectedAsset->path) : fs::path{};

            if (hasSelection)
            {
                std::string sizeLabel = "Size: ";
                if (selectedAsset->isDirectory)
                    sizeLabel += "Folder";
                else if (selectedAsset->fileSizeKnown)
                    sizeLabel += formatFileSize(selectedAsset->fileSize);
                else
                    sizeLabel += "Unavailable";

                ImGui::BeginDisabled();
                ImGui::MenuItem(sizeLabel.c_str());
                ImGui::EndDisabled();

                if (ImGui::MenuItem("Copy Full Path"))
                {
                    const std::string fullPath = toClipboardPath(selectedFile);
                    ImGui::SetClipboardText(fullPath.c_str());
                }

                ImGui::Separator();
            }

            if (ImGui::MenuItem("Cut", "Ctrl+X", false, hasSelection))
            {
                if (cutCallback) cutCallback();
            }
            if (ImGui::MenuItem("Copy", "Ctrl+C", false, hasSelection))
            {
                if (copyCallback) copyCallback();
            }
            bool canPaste = hasClipboardItemsCallback && hasClipboardItemsCallback();
            if (ImGui::MenuItem("Paste", "Ctrl+V", false, canPaste))
            {
                if (pasteCallback) pasteCallback();
            }

            ImGui::Separator();

            if (ImGui::MenuItem("Rename", nullptr, false, hasSelection))
            {
                renameFileName = StringUtil::wstringToUtf8(selectedFile.stem().wstring());
                showRenameFileModal = true;
            }
            if (ImGui::MenuItem("Delete", "Del", false, hasSelection))
            {
                triggerDeleteModal();
            }

            ImGui::Separator();

            if (hasSelection)
            {
                std::string selectedPath = StringUtil::wstringToUtf8(selectedFile.wstring());
                auto ref = asset::AssetRef::fromPath(selectedPath);

                if (ref.isValid())
                {
                    if (ImGui::MenuItem("Copy GUID"))
                    {
                        ImGui::SetClipboardText(ref.getGUID().toString().c_str());
                    }

                    if (ImGui::MenuItem("Find References"))
                    {
                        showReferencesModal = true;
                        referencesGuid = ref.getGUID();
                        referencesAssetPath = selectedPath;
                    }

                    if (ImGui::MenuItem("Show Dependencies"))
                    {
                        showDependenciesModal = true;
                        dependenciesGuid = ref.getGUID();
                        dependenciesAssetPath = selectedPath;
                    }
                }

                if (!selectedAsset->isDirectory)
                {
                    ImGui::Separator();
                    drawReimportMenuItems(selectedFile);
                }
            }

            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::drawReimportMenuItems(const fs::path& selectedFile)
    {
        // Evaluated while the popup is open, i.e. only on the frames the user has
        // the menu up — one small JSON read plus a registry query.
        const auto eligibility = reimport::evaluate(selectedFile);
        const bool busy = importInFlightProvider && importInFlightProvider();
        const bool enabled = eligibility.enabled && !busy;

        // A stale asset is one the engine can no longer load, and the renderer hides that
        // by substituting the default font — so the menu is the one place it can be said.
        const char* reimportLabel =
            eligibility.staleFormat ? "Reimport (format out of date)" : "Reimport";
        if (ImGui::MenuItem(reimportLabel, nullptr, false, enabled))
        {
            startReimport(selectedFile, eligibility, false);
        }
        // AllowWhenDisabled or the greyed-out cases never report a hover and the whole
        // point of eligibility.reason - telling the user WHY Reimport is unavailable -
        // is unreachable.
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            if (busy)
                ImGui::SetTooltip("An import is already running");
            else if (!eligibility.enabled && eligibility.staleFormat)
                ImGui::SetTooltip(
                    "This asset was written by an older engine and can no longer be loaded — "
                    "text using it renders in the built-in default font.\n"
                    "Reimport is unavailable: %s",
                    eligibility.reason.c_str());
            else if (!eligibility.enabled)
                ImGui::SetTooltip("%s", eligibility.reason.c_str());
            else if (eligibility.staleFormat)
                ImGui::SetTooltip(
                    "This asset was written by an older engine and can no longer be loaded — "
                    "text using it renders in the built-in default font.\n"
                    "Rebuild it from %s to fix that.",
                    fs::path(eligibility.sourcePath).filename().string().c_str());
            else if (eligibility.fractureSettingsGuessed)
                ImGui::SetTooltip(
                    "Rebuild this asset from %s. Its fracture settings were never recorded, "
                    "so you are asked to check them first",
                    fs::path(eligibility.sourcePath).filename().string().c_str());
            else if (eligibility.optionsUnavailable)
                ImGui::SetTooltip(
                    "Rebuild this asset from %s using the importer defaults — it was "
                    "imported before import options were recorded, so none were stored",
                    fs::path(eligibility.sourcePath).filename().string().c_str());
            else
                ImGui::SetTooltip("Rebuild this asset from %s using the stored import options",
                                  fs::path(eligibility.sourcePath).filename().string().c_str());
        }

        // Only worth offering when the importer actually exposes something to tweak.
        const bool withOptionsEnabled = enabled && !eligibility.descs.empty();
        if (ImGui::MenuItem("Reimport With Options...", nullptr, false, withOptionsEnabled))
        {
            startReimport(selectedFile, eligibility, true);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            if (withOptionsEnabled)
                ImGui::SetTooltip("Change the import settings and rebuild this asset");
            else if (enabled)
                ImGui::SetTooltip("This importer exposes no options to change");
            else if (busy)
                ImGui::SetTooltip("An import is already running");
            else
                ImGui::SetTooltip("%s", eligibility.reason.c_str());
        }
    }

    void ContentBrowserModals::startReimport(const fs::path& selectedFile,
                                             const reimport::Eligibility& eligibility, bool withOptions)
    {
        if (!eligibility.enabled)
            return;

        // VK-1847: guessed fracture settings are never replayed unseen.
        if (!withOptions && !eligibility.fractureSettingsGuessed)
        {
            reimport::run(eligibility.sourcePath, selectedFile.parent_path(), eligibility.storedOptions);
            return;
        }

        reimportTarget = eligibility;
        reimportDestDir = selectedFile.parent_path();
        reimportAssetName = StringUtil::wstringToUtf8(selectedFile.filename().wstring());
        // Seeded from the sidecar; drawImportOptions fills in declared defaults for
        // any key it does not find, which is what happens for an asset imported
        // before the options existed.
        reimportValues = eligibility.storedOptions;
        showReimportModal = true;
    }

    void ContentBrowserModals::drawReimportModal()
    {
        if (!showReimportModal)
            return;

        if (ImGui::BeginPopupModal("Reimport Asset", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Reimporting: %s", reimportAssetName.c_str());
            ImGui::BeginDisabled();
            ImGui::TextWrapped("Source: %s", reimportTarget.sourcePath.c_str());
            ImGui::EndDisabled();
            ImGui::Separator();

            importui::drawImportOptions(reimportTarget.descs, reimportValues);

            if (reimportTarget.fractureSettingsGuessed)
            {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.9f, 0.75f, 0.3f, 1.0f),
                                   "This mesh has a fractured version, but its fracture settings were\n"
                                   "never recorded. The values above are a best guess, so the number\n"
                                   "of fragments may change. Turn fracture off to leave it as it is.");
            }

            if (reimport::usesUnpersistedSettings(reimportTarget.type, reimportValues))
            {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.9f, 0.75f, 0.3f, 1.0f),
                                   "Texture compression and audio settings are not stored in the\n"
                                   ".vfmeta and will fall back to their defaults.");
            }

            if (reimportTarget.optionsUnavailable)
            {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.9f, 0.75f, 0.3f, 1.0f),
                                   "This asset was imported before import options were recorded,\n"
                                   "so the values above start from the importer defaults rather\n"
                                   "than from what it was originally baked with.");
            }

            ImGui::Separator();

            if (ImGui::Button("Reimport", ImVec2(120, 0)))
            {
                reimport::run(reimportTarget.sourcePath, reimportDestDir, reimportValues);
                ImGui::CloseCurrentPopup();
                showReimportModal = false;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)))
            {
                ImGui::CloseCurrentPopup();
                showReimportModal = false;
            }
            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::createFolder(const fs::path& currentPath, const std::string& folderName)
    {
        fs::path newFolderPath = currentPath / folderName;
        try
        {
            if (!fs::exists(newFolderPath))
            {
                fs::create_directory(newFolderPath);
                if (refreshCallback) refreshCallback();
            }
            else
            {
                vfLogWarning("Folder already exists.");
            }
        }
        catch (const fs::filesystem_error& e)
        {
            ImGui::Text("Failed to create folder: %s", e.what());
        }
    }

    void ContentBrowserModals::drawRenameModal(const fs::path& selectedFile)
    {
        if (showRenameFileModal &&
            ImGui::BeginPopupModal("Rename File", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Renaming: %s", StringUtil::wstringToUtf8(selectedFile.filename().wstring()).c_str());
            ImGui::Separator();

            char buffer[256];
            std::strncpy(buffer, renameFileName.c_str(), sizeof(buffer) - 1);
            buffer[sizeof(buffer) - 1] = '\0';
            if (ImGui::InputText("New Name", buffer, IM_ARRAYSIZE(buffer)))
            {
                renameFileName = std::string(buffer);
            }

            if (ImGui::Button("Rename", ImVec2(120, 0)))
            {
                if (!renameFileName.empty() && !selectedFile.empty())
                {
                    fs::path newPath = selectedFile.parent_path() / (renameFileName + selectedFile.extension().
                        string());

                    events::fileops::GetMoveRefusalQuery refusalQuery;
                    refusalQuery.paths = {StringUtil::wstringToUtf8(selectedFile.wstring())};
                    const std::string refusal = events::EventDispatcher::instance().query(refusalQuery);

                    if (!refusal.empty())
                    {
                        showError("Cannot rename", refusal, {});
                    }
                    else if (!fs::exists(newPath) || launch::renamesCaseOnly(selectedFile, newPath))
                    {
                        events::fileops::MoveFileCommand cmd;
                        cmd.sourcePath = StringUtil::wstringToUtf8(selectedFile.wstring());
                        cmd.destPath = StringUtil::wstringToUtf8(newPath.wstring());
                        auto result = events::EventDispatcher::instance().execute(cmd);
                        if (result.success)
                        {
                            if (refreshCallback) refreshCallback();
                        }
                        else
                        {
                            vfLogError("Failed to rename file: {}", result.errorMessage);
                            showError("Cannot rename", result.errorMessage, result.conflicts);
                        }
                    }
                    else
                    {
                        showError("Cannot rename", "A file with that name already exists.", {newPath.string()});
                    }
                }
                ImGui::CloseCurrentPopup();
                showRenameFileModal = false;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)))
            {
                ImGui::CloseCurrentPopup();
                showRenameFileModal = false;
            }
            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::drawDeleteModal()
    {
        if (showDeleteConfirmModal &&
            ImGui::BeginPopupModal("Delete File?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            const size_t targetCount = deleteTargets.size();

            if (!deleteDependentsChecked)
            {
                deleteDependentsChecked = true;
                deleteDependents.clear();

                auto& dispatcher = events::EventDispatcher::instance();

                // GUIDs of the files we're about to delete, so we can exclude
                // references between them (deleting them together is fine).
                std::vector<asset::AssetGUID> targetGuids;
                for (const auto& target : deleteTargets)
                {
                    events::assetdb::GetAssetGUIDQuery guidQuery;
                    guidQuery.path = target;
                    if (auto guidOpt = dispatcher.query(guidQuery))
                        targetGuids.push_back(*guidOpt);
                }

                // Aggregate, de-duplicated dependents across every target,
                // skipping any dependent that is itself being deleted.
                for (const auto& guid : targetGuids)
                {
                    events::assetdb::GetAssetDependentsQuery depsQuery;
                    depsQuery.guid = guid;
                    for (const auto& dep : dispatcher.query(depsQuery))
                    {
                        bool isTarget = std::find(targetGuids.begin(), targetGuids.end(), dep) != targetGuids.end();
                        bool alreadyListed = std::find(deleteDependents.begin(), deleteDependents.end(), dep) != deleteDependents.end();
                        if (!isTarget && !alreadyListed)
                            deleteDependents.push_back(dep);
                    }
                }
            }

            if (targetCount == 1)
            {
                ImGui::Text("Are you sure you want to delete:");
                ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.5f, 1.0f), "%s",
                                   fs::path(deleteTargets.front()).filename().string().c_str());
            }
            else
            {
                ImGui::Text("Are you sure you want to delete %zu items?", targetCount);
                ImGui::BeginChild("DeleteTargetsList", ImVec2(500, 120), true);
                for (const auto& target : deleteTargets)
                {
                    ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.5f, 1.0f), "%s",
                                       fs::path(target).filename().string().c_str());
                }
                ImGui::EndChild();
            }

            if (!deleteDependents.empty())
            {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                                   "Warning: %zu asset(s) reference these file(s):", deleteDependents.size());
                ImGui::BeginChild("DeleteDependentsList", ImVec2(500, 150), true);
                bool navigated = drawAssetGuidList(deleteDependents);
                ImGui::EndChild();
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                                   "Deleting will leave those references broken.");
                if (navigated)
                {
                    ImGui::CloseCurrentPopup();
                    showDeleteConfirmModal = false;
                    ImGui::EndPopup();
                    return;
                }
            }

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.3f, 1.0f), "Note: Files can be recovered via Undo (Ctrl+Z)");

            ImGui::Spacing();

            if (ImGui::Button("Delete", ImVec2(120, 0)))
            {
                if (!deleteTargets.empty() && !AsyncFileOperations::isBusy())
                {
                    AsyncFileOperations::deleteAsync(deleteTargets);
                }
                ImGui::CloseCurrentPopup();
                showDeleteConfirmModal = false;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)))
            {
                ImGui::CloseCurrentPopup();
                showDeleteConfirmModal = false;
            }
            ImGui::EndPopup();
        }
    }

    bool ContentBrowserModals::drawAssetGuidList(const std::vector<asset::AssetGUID>& guids)
    {
        auto& dispatcher = events::EventDispatcher::instance();
        bool navigated = false;

        for (const auto& guid : guids)
        {
            events::assetdb::GetAssetPathQuery pathQuery;
            pathQuery.guid = guid;
            auto pathOpt = dispatcher.query(pathQuery);

            if (!pathOpt)
            {
                // Stale graph entry (asset deleted/unregistered) — show it
                // instead of silently skipping so the count stays honest
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "<unresolved> %s",
                                   guid.toString().c_str());
                continue;
            }

            std::string label = *pathOpt + "##" + guid.toString();
            ImGui::Selectable(label.c_str());
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Double-click to show in Content Browser");
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    FolderSelectedNotification notification;
                    notification.folderPath = fs::path(*pathOpt).parent_path().string();
                    dispatcher.publish(notification);
                    navigated = true;
                }
            }
        }

        return navigated;
    }

    void ContentBrowserModals::drawReferencesModal()
    {
        if (showReferencesModal &&
            ImGui::BeginPopupModal("Asset References", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("References to: %s", referencesAssetPath.c_str());
            ImGui::Text("GUID: %s", referencesGuid.toString().c_str());
            ImGui::Separator();

            auto& dispatcher = events::EventDispatcher::instance();
            events::assetdb::GetAssetDependentsQuery depsQuery;
            depsQuery.guid = referencesGuid;
            auto dependentGuids = dispatcher.query(depsQuery);

            if (dependentGuids.empty())
            {
                ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "No assets reference this file.");
            }
            else
            {
                ImGui::Text("%zu asset(s) reference this file:", dependentGuids.size());
                ImGui::BeginChild("ReferencesList", ImVec2(500, 200), true);
                bool navigated = drawAssetGuidList(dependentGuids);
                ImGui::EndChild();
                if (navigated)
                {
                    ImGui::CloseCurrentPopup();
                    showReferencesModal = false;
                }
            }

            ImGui::Spacing();
            float buttonWidth = 120.0f;
            float windowWidth = ImGui::GetWindowWidth();
            ImGui::SetCursorPosX((windowWidth - buttonWidth) * 0.5f);
            if (ImGui::Button("Close", ImVec2(buttonWidth, 0)))
            {
                ImGui::CloseCurrentPopup();
                showReferencesModal = false;
            }
            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::drawDependenciesModal()
    {
        if (showDependenciesModal &&
            ImGui::BeginPopupModal("Asset Dependencies", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Dependencies of: %s", dependenciesAssetPath.c_str());
            ImGui::Text("GUID: %s", dependenciesGuid.toString().c_str());
            ImGui::Separator();

            auto& dispatcher = events::EventDispatcher::instance();
            events::assetdb::GetAssetDependenciesQuery depsQuery;
            depsQuery.guid = dependenciesGuid;
            auto depGuids = dispatcher.query(depsQuery);

            if (depGuids.empty())
            {
                ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "This asset has no dependencies.");
            }
            else
            {
                ImGui::Text("This asset depends on %zu asset(s):", depGuids.size());
                ImGui::BeginChild("DependenciesList", ImVec2(500, 200), true);
                bool navigated = drawAssetGuidList(depGuids);
                ImGui::EndChild();
                if (navigated)
                {
                    ImGui::CloseCurrentPopup();
                    showDependenciesModal = false;
                }
            }

            ImGui::Spacing();
            float buttonWidth = 120.0f;
            float windowWidth = ImGui::GetWindowWidth();
            ImGui::SetCursorPosX((windowWidth - buttonWidth) * 0.5f);
            if (ImGui::Button("Close", ImVec2(buttonWidth, 0)))
            {
                ImGui::CloseCurrentPopup();
                showDependenciesModal = false;
            }
            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::drawErrorModal()
    {
        if (showErrorModal &&
            ImGui::BeginPopupModal("Error##FileOpsError", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "Error: %s", errorTitle.c_str());
            ImGui::Separator();

            ImGui::TextWrapped("%s", errorMessage.c_str());

            if (!errorDetails.empty())
            {
                ImGui::Spacing();
                ImGui::Text("Details:");
                ImGui::BeginChild("ErrorDetails", ImVec2(400, 100), true);
                for (const auto& detail : errorDetails)
                {
                    ImGui::BulletText("%s", detail.c_str());
                }
                ImGui::EndChild();
            }

            ImGui::Spacing();
            float buttonWidth = 120.0f;
            float windowWidth = ImGui::GetWindowWidth();
            ImGui::SetCursorPosX((windowWidth - buttonWidth) * 0.5f);

            if (ImGui::Button("OK", ImVec2(buttonWidth, 0)))
            {
                ImGui::CloseCurrentPopup();
                showErrorModal = false;
                errorTitle.clear();
                errorMessage.clear();
                errorDetails.clear();
            }
            ImGui::EndPopup();
        }
    }

    void ContentBrowserModals::drawResultModal()
    {
        if (showResultModal &&
            ImGui::BeginPopupModal("Regenerate Metadata##RegenMetaResult", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.55f, 1.0f), "%s", resultTitle.c_str());
            ImGui::Separator();

            ImGui::TextWrapped("%s", resultMessage.c_str());

            if (!resultDetails.empty())
            {
                ImGui::Spacing();
                ImGui::Text("Failures:");
                ImGui::BeginChild("ResultDetails", ImVec2(500, 140), true);
                for (const auto& detail : resultDetails)
                {
                    ImGui::BulletText("%s", detail.c_str());
                }
                ImGui::EndChild();
            }

            ImGui::Spacing();
            float buttonWidth = 120.0f;
            float windowWidth = ImGui::GetWindowWidth();
            ImGui::SetCursorPosX((windowWidth - buttonWidth) * 0.5f);

            if (ImGui::Button("OK", ImVec2(buttonWidth, 0)))
            {
                ImGui::CloseCurrentPopup();
                showResultModal = false;
                resultTitle.clear();
                resultMessage.clear();
                resultDetails.clear();
            }
            ImGui::EndPopup();
        }
    }
}
