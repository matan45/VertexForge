#include "ImportOptionsWidgets.hpp"
#include <imgui.h>
#include <algorithm>
#include <iterator>
#include <string_view>
#include <variant>

namespace windows::importui
{
    namespace
    {
        using OptionValues = std::map<std::string, importConfig::ImportOptionValue>;

        // An option that only matters while another one has a certain value (VK-1847). Kept here and
        // not in ImportOptionDesc, whose layout importer plugins compile against.
        struct VisibilityRule
        {
            std::string_view key;
            const char* controller;
            importConfig::ImportOptionValue shownWhen;
        };

        const VisibilityRule visibilityRules[] = {
            {"vhacdPreset", "generateConvexDecomposition", true},
            {"vhacdMaxHulls", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"vhacdMaxVerticesPerHull", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"vhacdResolution", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"vhacdMinVolumeError", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"vhacdMaxRecursionDepth", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"vhacdShrinkWrap", "vhacdPreset", static_cast<int32_t>(importConfig::VHACDPreset::Custom)},
            {"fractureFragmentCount", "generateFractureData", true},
            {"fractureSeedDistribution", "generateFractureData", true},
            {"fractureRandomSeed", "generateFractureData", true},
            {"fractureInnerUVScale", "generateFractureData", true},
            {"fractureConvexHulls", "generateFractureData", true},
            {"fractureClusterCount", "fractureSeedDistribution",
             static_cast<int32_t>(importConfig::FractureSeedDistribution::Clustered)},
            {"fractureClusterRadius", "fractureSeedDistribution",
             static_cast<int32_t>(importConfig::FractureSeedDistribution::Clustered)},
        };

        // Follows the chain (max hulls -> preset -> decomposition on). An option without a rule, such
        // as every plugin's, is always visible.
        bool isVisible(std::string_view key, const OptionValues& values)
        {
            const auto rule = std::find_if(std::begin(visibilityRules), std::end(visibilityRules),
                                           [key](const VisibilityRule& r) { return r.key == key; });
            if (rule == std::end(visibilityRules))
                return true;

            const auto controller = values.find(rule->controller);
            if (controller == values.end())
                return true; // this importer has no such controller
            return controller->second == rule->shownWhen && isVisible(rule->controller, values);
        }
    }

    bool drawImportOptions(const std::vector<import::ImportOptionDesc>& descs,
                           std::map<std::string, importConfig::ImportOptionValue>& values)
    {
        bool changed = false;

        // try_emplace seeds the declared default the first time an option is seen and
        // leaves an already-chosen (or sidecar-loaded) value alone. All of them before
        // drawing: hidden options are recorded too, and visibility reads other options.
        for (const auto& desc : descs)
            values.try_emplace(desc.key, desc.defaultValue);

        for (const auto& desc : descs)
        {
            if (!isVisible(desc.key, values))
                continue;

            const auto stored = values.find(desc.key);

            switch (desc.type)
            {
                case import::ImportOptionDesc::Type::Bool:
                {
                    bool value = std::holds_alternative<bool>(stored->second) &&
                                 std::get<bool>(stored->second);
                    if (ImGui::Checkbox(desc.label.c_str(), &value))
                    {
                        stored->second = value;
                        changed = true;
                    }
                    break;
                }
                case import::ImportOptionDesc::Type::Int:
                {
                    int value = std::holds_alternative<int32_t>(stored->second)
                                ? std::get<int32_t>(stored->second) : 0;
                    // No range declared (min == max): any value goes, e.g. a random seed.
                    const bool edited = desc.minValue == desc.maxValue
                        ? ImGui::InputInt(desc.label.c_str(), &value)
                        : ImGui::SliderInt(desc.label.c_str(), &value, static_cast<int>(desc.minValue),
                                           static_cast<int>(desc.maxValue), "%d", ImGuiSliderFlags_AlwaysClamp);
                    if (edited)
                    {
                        stored->second = static_cast<int32_t>(value);
                        changed = true;
                    }
                    break;
                }
                case import::ImportOptionDesc::Type::Float:
                {
                    float value = std::holds_alternative<float>(stored->second)
                                  ? std::get<float>(stored->second) : 0.0f;
                    if (ImGui::SliderFloat(desc.label.c_str(), &value, desc.minValue, desc.maxValue))
                    {
                        stored->second = value;
                        changed = true;
                    }
                    break;
                }
                case import::ImportOptionDesc::Type::Enum:
                {
                    int value = std::holds_alternative<int32_t>(stored->second)
                                ? std::get<int32_t>(stored->second) : 0;
                    std::vector<const char*> names;
                    names.reserve(desc.enumNames.size());
                    for (const auto& name : desc.enumNames)
                        names.push_back(name.c_str());
                    if (ImGui::Combo(desc.label.c_str(), &value, names.data(),
                                     static_cast<int>(names.size())))
                    {
                        stored->second = static_cast<int32_t>(value);
                        changed = true;
                    }
                    break;
                }
            }

            if (!desc.tooltip.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", desc.tooltip.c_str());
        }

        return changed;
    }
}
