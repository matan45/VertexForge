#include "FoliageBrushToolPanel.hpp"
#include "../vegetation/ScatterRuleWidget.hpp"
#include "../vegetation/ScatterProfileAssetIO.hpp"
#include "../terrain/TerrainEditState.hpp"
#include "vegetation/ScatterProfileSerialization.hpp"
#include "events/EventDispatcher.hpp"
#include "events/foliage/FoliageBrushEvents.hpp"
#include "events/foliage/FoliageEvents.hpp"
#include <imgui.h>
#include <algorithm>
#include <cstring>
#include <optional>
#include <string>

namespace windows
{
    FoliageBrushToolPanel::~FoliageBrushToolPanel()
    {
        if (subscribed)
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.unsubscribe(modeToken);
            dispatcher.unsubscribe(scatterToken);
        }
    }

    void FoliageBrushToolPanel::subscribe()
    {
        if (subscribed) return;

        auto& dispatcher = events::EventDispatcher::instance();

        modeToken = dispatcher.subscribe<events::foliageBrush::FoliageBrushModeChangedNotification>(
            [this](const auto& n)
            {
                visible = n.isActive;
                if (n.isActive)
                {
                    // Sync the local palette FROM the service first: a palette loaded from
                    // disk already lives on TerrainService, and we must reflect (not clobber)
                    // it. Only push the brush params on activate — the palette stays as-is
                    // until the user edits it (drawPaletteSection pushes on edit).
                    paletteEntries = events::EventDispatcher::instance().query(
                        events::foliage::GetFoliagePaletteQuery{});
                    if (selectedPaletteIndex >= static_cast<int>(paletteEntries.size()))
                        selectedPaletteIndex = -1;
                    pushParams();

                    // Sync the scatter profile FROM the service (a disk-loaded profile lives there).
                    scatterProfile = events::EventDispatcher::instance().query(
                        events::foliage::GetFoliageScatterProfileQuery{});
                    scatterSeed = static_cast<int>(scatterProfile.globalSeed);
                }
            });

        scatterToken = dispatcher.subscribe<events::foliage::FoliageScatterBakeCompletedNotification>(
            [this](const auto& n)
            {
                lastPlacedCount = static_cast<int>(n.placedCount);
                lastTotalCount = static_cast<int>(n.totalCount);
                lastBudgetExceeded = n.budgetExceeded;
            });

        subscribed = true;
    }

    void FoliageBrushToolPanel::draw()
    {
        if (!subscribed) subscribe();
        if (!visible) return;

        ImGui::SetNextWindowSize(ImVec2(320, 0), ImGuiCond_FirstUseEver);

        if (!ImGui::Begin("Foliage Brush Tool", &visible))
        {
            ImGui::End();
            return;
        }

        const char* modes[] = {"Paint", "Erase"};
        if (ImGui::Combo("Mode", &selectedMode, modes, IM_ARRAYSIZE(modes)))
        {
            events::foliageBrush::SetFoliageBrushModeCommand cmd;
            cmd.mode = static_cast<foliage::FoliageBrushMode>(selectedMode);
            events::EventDispatcher::instance().execute(cmd);
        }

        if (selectedMode == static_cast<int>(foliage::FoliageBrushMode::Erase))
        {
            if (ImGui::Checkbox("Erase Selected Type Only", &eraseSelectedTypeOnly))
                pushParams();
        }

        ImGui::Separator();
        drawBrushSettings();

        ImGui::Separator();
        drawPaletteSection();

        ImGui::Separator();
        drawScatterControls();

        ImGui::End();

        if (!visible)
        {
            events::foliageBrush::SetFoliageBrushModeActiveCommand cmd;
            cmd.active = false;
            events::EventDispatcher::instance().execute(cmd);
        }
    }

    void FoliageBrushToolPanel::drawBrushSettings()
    {
        if (!ImGui::CollapsingHeader("Brush Settings", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        bool changed = false;

        changed |= ImGui::SliderFloat("Radius", &brushRadius, 0.1f, 100.0f);
        changed |= ImGui::SliderFloat("Density", &brushDensity, 0.01f, 10.0f);
        changed |= ImGui::SliderFloat("Spacing", &brushSpacing, 0.1f, 50.0f);
        changed |= ImGui::SliderFloat("Position Jitter", &positionJitter, 0.0f, 1.0f);

        const char* falloffTypes[] = {"Constant", "Linear", "Smooth", "Sharp"};
        changed |= ImGui::Combo("Falloff", &falloffIndex, falloffTypes, IM_ARRAYSIZE(falloffTypes));

        const char* placementModes[] = {"Spray", "Single"};
        changed |= ImGui::Combo("Placement Mode", &placementModeIndex, placementModes, IM_ARRAYSIZE(placementModes));

        // Flow rate only throttles the continuous Spray airbrush; Single places one hero per click.
        if (placementModeIndex == static_cast<int>(foliage::FoliagePlacementMode::Spray))
        {
            changed |= ImGui::SliderFloat("Flow Rate", &flowRate, 0.1f, 100.0f);
        }

        changed |= ImGui::ColorEdit4("Tint", tintColor);

        if (changed)
        {
            pushParams();
        }
    }

    void FoliageBrushToolPanel::drawPaletteSection()
    {
        if (!ImGui::CollapsingHeader("Foliage Palette", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        drawPaletteCombo();

        ImGui::Separator();

        int removeIndex = -1;

        for (int i = 0; i < static_cast<int>(paletteEntries.size()); ++i)
        {
            drawPaletteEntry(i, removeIndex);
        }

        if (removeIndex >= 0)
        {
            paletteDirty = true;
            paletteEntries.erase(paletteEntries.begin() + removeIndex);

            if (selectedPaletteIndex == removeIndex)
            {
                selectedPaletteIndex = -1;
                events::foliageBrush::SetFoliageBrushSelectedEntryCommand selCmd;
                selCmd.index = -1;
                events::EventDispatcher::instance().execute(selCmd);
            }
            else if (selectedPaletteIndex > removeIndex)
            {
                --selectedPaletteIndex;
                events::foliageBrush::SetFoliageBrushSelectedEntryCommand selCmd;
                selCmd.index = selectedPaletteIndex;
                events::EventDispatcher::instance().execute(selCmd);
            }
        }

        if (ImGui::Button("Add Entry"))
        {
            paletteDirty = true;
            paletteEntries.push_back(foliage::FoliageType{});
        }

        // Any add/remove/field edit re-publishes the whole palette so TerrainService and
        // the render collector pick up the change (this is what makes painted foliage render).
        if (paletteDirty)
        {
            pushPalette();
            paletteDirty = false;
        }
    }

    void FoliageBrushToolPanel::drawPaletteCombo()
    {
        std::string preview = "All (Random)";
        if (selectedPaletteIndex >= 0 && selectedPaletteIndex < static_cast<int>(paletteEntries.size()))
        {
            const auto& sel = paletteEntries[selectedPaletteIndex];
            preview = "Entry " + std::to_string(selectedPaletteIndex);
            if (!sel.meshPath.empty())
            {
                auto pos = sel.meshPath.find_last_of("\\/");
                std::string filename = (pos != std::string::npos)
                    ? sel.meshPath.substr(pos + 1) : sel.meshPath;
                preview += " - " + filename;
            }
        }

        if (ImGui::BeginCombo("Paint Entry", preview.c_str()))
        {
            bool isAllSelected = (selectedPaletteIndex == -1);
            if (ImGui::Selectable("All (Random)", isAllSelected))
            {
                selectedPaletteIndex = -1;
                events::foliageBrush::SetFoliageBrushSelectedEntryCommand cmd;
                cmd.index = -1;
                events::EventDispatcher::instance().execute(cmd);
            }
            if (isAllSelected) ImGui::SetItemDefaultFocus();

            for (int i = 0; i < static_cast<int>(paletteEntries.size()); ++i)
            {
                std::string itemLabel = "Entry " + std::to_string(i);
                if (!paletteEntries[i].meshPath.empty())
                {
                    auto pos = paletteEntries[i].meshPath.find_last_of("\\/");
                    std::string filename = (pos != std::string::npos)
                        ? paletteEntries[i].meshPath.substr(pos + 1) : paletteEntries[i].meshPath;
                    itemLabel += " - " + filename;
                }
                bool isSelected = (selectedPaletteIndex == i);
                if (ImGui::Selectable(itemLabel.c_str(), isSelected))
                {
                    selectedPaletteIndex = i;
                    events::foliageBrush::SetFoliageBrushSelectedEntryCommand cmd;
                    cmd.index = i;
                    events::EventDispatcher::instance().execute(cmd);
                }
                if (isSelected) ImGui::SetItemDefaultFocus();
            }

            ImGui::EndCombo();
        }
    }

    void FoliageBrushToolPanel::drawPaletteEntry(int index, int& removeIndex)
    {
        ImGui::PushID(index);
        auto& entry = paletteEntries[index];

        ImVec4 headerColor = (selectedPaletteIndex == index)
            ? ImVec4(0.2f, 0.4f, 0.8f, 1.0f)
            : ImVec4(0.2f, 0.6f, 0.2f, 1.0f);

        ImGui::PushStyleColor(ImGuiCol_Header, headerColor);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
            ImVec4(headerColor.x + 0.1f, headerColor.y + 0.1f, headerColor.z + 0.1f, 1.0f));

        std::string label = "Entry " + std::to_string(index);
        if (!entry.meshPath.empty())
        {
            auto pos = entry.meshPath.find_last_of("\\/");
            std::string filename = (pos != std::string::npos)
                ? entry.meshPath.substr(pos + 1) : entry.meshPath;
            label += " - " + filename;
        }
        if (ImGui::TreeNode("Entry", "%s", label.c_str()))
        {
            bool changed = false;

            // --- Identity ---
            char meshBuf[256] = {};
            strncpy(meshBuf, entry.meshPath.c_str(), sizeof(meshBuf) - 1);
            ImGui::InputText("Mesh Path", meshBuf, sizeof(meshBuf), ImGuiInputTextFlags_ReadOnly);
            ImGui::SameLine();
            if (ImGui::Button("Browse##mesh"))
            {
                std::vector<std::pair<std::wstring, std::wstring>> filters = {
                    {L"Mesh Files", L"*.vfMesh"}
                };
                std::string selectedPath = fileDialog.openFileDialog(filters);
                if (!selectedPath.empty())
                {
                    entry.meshPath = selectedPath;
                    changed = true;
                }
            }

            char matBuf[256] = {};
            strncpy(matBuf, entry.materialPath.c_str(), sizeof(matBuf) - 1);
            ImGui::InputText("Material Path", matBuf, sizeof(matBuf), ImGuiInputTextFlags_ReadOnly);
            ImGui::SameLine();
            if (ImGui::Button("Browse##mat"))
            {
                std::vector<std::pair<std::wstring, std::wstring>> filters = {
                    {L"Material Files", L"*.vfMat;*.vfMatInstance"}
                };
                std::string selectedPath = fileDialog.openFileDialog(filters);
                if (!selectedPath.empty())
                {
                    entry.materialPath = selectedPath;
                    changed = true;
                }
            }

            // --- Selection ---
            changed |= ImGui::DragFloat("Weight", &entry.weight, 0.1f, 0.01f, 100.0f);
            changed |= ImGui::DragFloat("Density Scale", &entry.densityScale, 0.01f, 0.0f, 10.0f);
            changed |= ImGui::Checkbox("Affected by Density Scale", &entry.affectedByDensityScale);

            // --- Placement transform ---
            changed |= ImGui::DragFloat2("Scale Range", &entry.scaleRange.x, 0.01f, 0.01f, 10.0f);
            changed |= ImGui::DragFloat2("Height Range", &entry.heightRange.x, 0.01f, 0.01f, 10.0f);
            changed |= ImGui::DragFloat2("Rotation Y Range", &entry.rotationYRange.x, 1.0f, 0.0f, 360.0f);
            changed |= ImGui::DragFloat("Random Tilt", &entry.randomTilt, 0.5f, 0.0f, 90.0f, "%.1f deg");
            changed |= ImGui::Checkbox("Align To Normal", &entry.alignToNormal);

            // --- Placement masks ---
            changed |= ImGui::DragFloat("Min Slope", &entry.minSlopeDeg, 1.0f, 0.0f, 90.0f, "%.0f deg");
            changed |= ImGui::DragFloat("Max Slope", &entry.maxSlopeDeg, 1.0f, 0.0f, 90.0f, "%.0f deg");
            changed |= ImGui::DragFloat2("Altitude Range", &entry.altitudeRange.x, 1.0f, -100000.0f, 100000.0f);

            // --- Rendering ---
            changed |= ImGui::DragFloat("Start Cull Distance", &entry.startCullDistance, 1.0f, 0.0f, 100000.0f);
            changed |= ImGui::DragFloat("End Cull Distance", &entry.endCullDistance, 1.0f, 0.0f, 100000.0f);
            changed |= ImGui::Checkbox("Cast Shadow", &entry.castShadow);

            // --- Wind ---
            changed |= ImGui::Checkbox("Receive Wind", &entry.receiveWind);
            if (entry.receiveWind)
            {
                changed |= ImGui::DragFloat("Wind Strength", &entry.windStrength, 0.01f, 0.0f, 10.0f);
                changed |= ImGui::DragFloat("Wind Stiffness", &entry.windStiffness, 0.01f, 0.0f, 10.0f);
            }

            // --- Gameplay ---
            changed |= ImGui::Checkbox("Collision", &entry.collision);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("Nav Contribute", &entry.navContribute);
            if (entry.collision)
            {
                // VK-1584: proximity colliders build one cached shape per type from this choice.
                const char* shapeItems[] = {"Capsule", "Convex Hull", "Box"};
                int shapeIdx = static_cast<int>(entry.colliderShape);
                if (ImGui::Combo("Collider Shape", &shapeIdx, shapeItems, IM_ARRAYSIZE(shapeItems)))
                {
                    entry.colliderShape = static_cast<foliage::FoliageColliderShape>(shapeIdx);
                    changed = true;
                }
            }

            // --- Editor ---
            changed |= ImGui::Checkbox("Visible", &entry.visible);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("Paint Enabled", &entry.paintEnabled);

            if (changed) paletteDirty = true;

            if (ImGui::Button("Remove"))
            {
                removeIndex = index;
            }

            ImGui::TreePop();
        }

        ImGui::PopStyleColor(2);
        ImGui::PopID();
    }

    uint32_t FoliageBrushToolPanel::packTint() const
    {
        auto toByte = [](float v) -> uint32_t
        {
            return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
        };
        // 0xRRGGBBAA — R in the MSB. Default {1,1,1,1} -> 0xFFFFFFFF (no tint).
        return (toByte(tintColor[0]) << 24)
             | (toByte(tintColor[1]) << 16)
             | (toByte(tintColor[2]) << 8)
             |  toByte(tintColor[3]);
    }

    void FoliageBrushToolPanel::pushParams()
    {
        foliage::FoliageBrushParams params;
        params.radius = brushRadius;
        params.density = brushDensity;
        params.spacing = brushSpacing;
        params.positionJitter = positionJitter;
        params.falloff = static_cast<terrain::BrushFalloff>(falloffIndex);
        params.placementMode = static_cast<foliage::FoliagePlacementMode>(placementModeIndex);
        params.flowRate = flowRate;
        params.tint = packTint();
        params.eraseSelectedTypeOnly = eraseSelectedTypeOnly;

        events::foliageBrush::SetFoliageBrushParamsCommand cmd;
        cmd.params = params;
        events::EventDispatcher::instance().execute(cmd);
    }

    void FoliageBrushToolPanel::pushPalette()
    {
        events::foliage::SetFoliagePaletteCommand cmd;
        cmd.palette = paletteEntries;
        events::EventDispatcher::instance().execute(cmd);
    }

    void FoliageBrushToolPanel::drawScatterControls()
    {
        if (!ImGui::CollapsingHeader("Scatter Rules"))
            return;

        ImGui::TextDisabled("Rule-driven procedural MESH placement (bake).");

        // Reusable .vfScatterProfile asset (VK-1585): author once, apply across scenes.
        if (ImGui::Button("New##foliageScatter"))
        {
            scatterProfile = vegetation::ScatterProfile{};
            scatterProfile.domain = vegetation::ScatterDomain::Mesh;
            scatterSeed = static_cast<int>(scatterProfile.globalSeed);
            pushScatterProfile();
        }
        ImGui::SameLine();
        if (ImGui::Button("Load...##foliageScatter"))
        {
            std::string path = fileDialog.openFileDialog(
                {{L"VF Scatter Profile (*.vfScatterProfile)", L"*.vfScatterProfile"}});
            if (!path.empty() && vegetation::loadScatterProfileFile(path, scatterProfile))
            {
                scatterSeed = static_cast<int>(scatterProfile.globalSeed);
                pushScatterProfile();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Save As...##foliageScatter"))
        {
            std::string path = fileDialog.saveFileDialog(
                {{L"VF Scatter Profile (*.vfScatterProfile)", L"*.vfScatterProfile"}}, L"vfScatterProfile");
            if (!path.empty())
            {
                scatterProfile.domain = vegetation::ScatterDomain::Mesh;
                saveScatterProfileAsset(path, scatterProfile);
            }
        }
        ImGui::Separator();

        bool changed = false;

        if (ImGui::DragInt("Global Seed", &scatterSeed, 1.0f, 0, 1000000))
        {
            if (scatterSeed < 0) scatterSeed = 0;
            scatterProfile.globalSeed = static_cast<uint32_t>(scatterSeed);
            changed = true;
        }
        changed |= ImGui::SliderFloat("Density Scale", &scatterProfile.globalDensityScale, 0.0f, 1.0f, "%.2f");

        int removeIndex = -1;
        for (int i = 0; i < static_cast<int>(scatterProfile.rules.size()); ++i)
            drawScatterRuleEditor(i, scatterProfile.rules[i],
                                  static_cast<int>(paletteEntries.size()), 3000, removeIndex, changed);

        if (removeIndex >= 0)
        {
            scatterProfile.rules.erase(scatterProfile.rules.begin() + removeIndex);
            changed = true;
        }

        if (ImGui::Button("Add Rule"))
        {
            scatterProfile.rules.emplace_back();
            changed = true;
        }

        // Biome-layered rule sets (VK-1585).
        drawBiomeListEditor(scatterProfile.biomes, static_cast<int>(paletteEntries.size()), changed);

        if (changed)
            pushScatterProfile();

        ImGui::Separator();
        const std::string blocker = terrainEditBlocker();
        ImGui::BeginDisabled(!blocker.empty());
        if (ImGui::Button("Bake / Regenerate Foliage Scatter"))
            generateScatter(true);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s",
                              blocker.empty()
                                  ? "Regenerate procedural mesh foliage across the whole terrain; hand-painted is kept"
                                  : blocker.c_str());

        if (lastPlacedCount >= 0)
        {
            ImGui::Text("Placed %d (total %d)", lastPlacedCount, lastTotalCount);
            if (lastBudgetExceeded)
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.2f, 1.0f),
                                   "Budget exceeded - some instances skipped");
        }
    }

    void FoliageBrushToolPanel::pushScatterProfile()
    {
        events::foliage::SetFoliageScatterProfileCommand cmd;
        cmd.profile = scatterProfile;
        events::EventDispatcher::instance().execute(cmd);
    }

    void FoliageBrushToolPanel::generateScatter(bool replaceProcedural)
    {
        pushScatterProfile(); // keep the persisted profile in sync before baking

        events::foliage::GenerateFoliageScatterCommand cmd;
        cmd.region = std::nullopt; // whole active terrain
        cmd.profile = scatterProfile;
        cmd.profile.globalSeed = static_cast<uint32_t>(scatterSeed);
        cmd.seed = static_cast<uint32_t>(scatterSeed);
        cmd.replaceProcedural = replaceProcedural;
        events::EventDispatcher::instance().execute(cmd);
    }
}
