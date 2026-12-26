#pragma once
#include "AssetMetadata.hpp"
#include <filesystem>
#include <optional>
#include <string>

namespace asset
{
    class AssetMetadataSerializer
    {
    public:
        static bool save(const AssetMetadata& metadata, const std::filesystem::path& metaPath);
        static std::optional<AssetMetadata> load(const std::filesystem::path& metaPath);

        // After load() returned nothing: whether the .vfmeta may be written with a new GUID. False, with a warning,
        // when a file is there that cannot be read: damaged, or held by another program for a moment. Every
        // reference to the asset resolves through the GUID in it, so the caller leaves the file alone.
        static bool mayCreate(const std::filesystem::path& metaPath);

        static std::filesystem::path getMetaPath(const std::filesystem::path& assetPath);

        static std::string assetTypeToString(resource::AssetType type);
        static resource::AssetType stringToAssetType(const std::string& str);
    };
}
