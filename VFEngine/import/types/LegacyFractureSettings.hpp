#pragma once

#include <config/Config.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <nlohmann/json.hpp>

namespace types
{
    // The file generateAndSaveFracturedMesh writes beside <name>.vfMesh.
    inline std::filesystem::path fracturedMeshPathFor(const std::filesystem::path& meshPath)
    {
        return meshPath.parent_path() /
            (meshPath.stem().string() + "_fractured" + meshPath.extension().string());
    }

    // VK-1847: a mesh imported before its fracture settings were recorded. Returns the options to
    // start a reimport from, or an empty map when `storedOptions` already records them or the mesh
    // has no fractured version.
    //
    // The values are a best guess from the fractured asset's .vfmeta, read as raw JSON because that
    // sidecar has no valid GUID and AssetMetadataSerializer refuses it. Its fragmentCount is the
    // number of pieces produced, which can be lower than the number asked for; the hull and cluster
    // settings were never stored. A sidecar that lost its fracture data gives defaults.
    inline std::map<std::string, importConfig::ImportOptionValue> legacyFractureOptions(
        const std::filesystem::path& meshPath,
        const std::map<std::string, importConfig::ImportOptionValue>& storedOptions)
    {
        std::map<std::string, importConfig::ImportOptionValue> options;
        if (storedOptions.contains("generateFractureData"))
            return options;

        const std::filesystem::path fracturedPath = fracturedMeshPathFor(meshPath);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(fracturedPath, ec))
            return options;

        options["generateFractureData"] = true;

        std::ifstream file(fracturedPath.string() + ".vfmeta", std::ios::binary);
        const auto json = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
        if (!json.is_object() || !json.contains("fractureData") || !json["fractureData"].is_object())
            return options;

        const auto& data = json["fractureData"];
        const auto readInteger = [&data](const char* key, int64_t& out)
        {
            const auto it = data.find(key);
            if (it == data.end() || !it->is_number_integer())
                return false;
            out = it->get<int64_t>();
            return true;
        };

        int64_t value = 0;
        if (readInteger("fragmentCount", value))
            options["fractureFragmentCount"] = static_cast<int32_t>(std::clamp<int64_t>(value, 2, 100));
        if (readInteger("seedDistribution", value))
            options["fractureSeedDistribution"] = static_cast<int32_t>(std::clamp<int64_t>(value, 0, 1));
        if (readInteger("randomSeed", value))
            options["fractureRandomSeed"] = static_cast<int32_t>(static_cast<uint32_t>(value));
        if (const auto it = data.find("innerUVScale"); it != data.end() && it->is_number())
            options["fractureInnerUVScale"] = std::clamp(it->get<float>(), 0.1f, 10.0f);
        return options;
    }
}
