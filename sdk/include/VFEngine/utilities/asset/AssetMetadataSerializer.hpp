#pragma once
#include "AssetMetadata.hpp"
#include <filesystem>
#include <optional>
#include <string>

namespace asset
{
    enum class MetaFileState
    {
        Missing,
        Readable,
        NoGuid,  // readable, but without a GUID, as the .vfmeta of a fractured mesh was before VK-1847
        Damaged, // its bytes are no .vfmeta
        InUse    // it is there, but cannot be read: another program holds it
    };

    // What one look at a .vfmeta found (VK-1933).
    struct MetaFileContent
    {
        MetaFileState state = MetaFileState::Missing;
        std::optional<AssetMetadata> metadata; // Readable; NoGuid: the rest of the file, when that can be read
        std::optional<AssetGUID> guidInText;   // Damaged: the one GUID that its text still names
        std::string problem;                   // Damaged, InUse: what is wrong, for the log
    };

    class AssetMetadataSerializer
    {
    public:
        static bool save(const AssetMetadata& metadata, const std::filesystem::path& metaPath);
        static std::optional<AssetMetadata> load(const std::filesystem::path& metaPath);

        // Logs nothing about the state: load() and mayCreate() do.
        static MetaFileContent read(const std::filesystem::path& metaPath);

        // After load() returned nothing: whether the .vfmeta may be written with a new GUID. False, with a warning,
        // when a file is there that cannot be read: damaged, or held by another program for a moment. Every
        // reference to the asset resolves through the GUID in it, so the caller leaves the file alone.
        static bool mayCreate(const std::filesystem::path& metaPath);

        static std::filesystem::path getMetaPath(const std::filesystem::path& assetPath);

        static std::string assetTypeToString(resource::AssetType type);
        static resource::AssetType stringToAssetType(const std::string& str);
    };
}
