#include "FractureCentres.hpp"

#include <asset/AssetMetadataSerializer.hpp>
#include <resource/VirtualFileSystem.hpp>

#include <algorithm>
#include <exception>
#include <filesystem>

namespace services::destruction_internal
{
    FractureCentres loadFractureCentres(const std::string& meshPath)
    {
        FractureCentres result;
        if (meshPath.empty())
        {
            result.status = FractureCentresStatus::NoAssetPath;
            return result;
        }

        try
        {
            const std::filesystem::path metaPath = asset::AssetMetadataSerializer::getMetaPath(meshPath);
            // The .vfpak entry when the path maps to one (a relative path, or an absolute one inside the .vfpak's
            // folder), else the loose file: the source AssetMetadataSerializer::load reads.
            if (!resource::VirtualFileSystem::instance().exists(metaPath.string()))
            {
                result.status = FractureCentresStatus::MetaMissing;
                return result;
            }

            const auto meta = asset::AssetMetadataSerializer::load(metaPath);
            if (!meta)
            {
                result.status = FractureCentresStatus::MetaUnreadable;
                return result;
            }
            if (!meta->fractureData.has_value())
            {
                result.status = FractureCentresStatus::NoFractureData;
                return result;
            }

            const auto& fragments = meta->fractureData->fragments;
            result.centres.reserve(fragments.size());
            for (const auto& fragment : fragments)
            {
                result.centres.push_back(fragment.centerOfMass);
            }
            result.status = FractureCentresStatus::Loaded;
        }
        catch (const std::exception&)
        {
            // A path this process cannot spell (text that is not UTF-8) or a disk check that failed.
            result.centres.clear();
            result.status = FractureCentresStatus::MetaUnreadable;
        }
        return result;
    }

    bool isMissingFractureData(FractureCentresStatus status)
    {
        return status == FractureCentresStatus::NoAssetPath || status == FractureCentresStatus::MetaMissing ||
               status == FractureCentresStatus::MetaUnreadable;
    }

    uint32_t spawnableFragments(const FractureCentres& entry, uint32_t requested)
    {
        if (entry.centres.empty())
        {
            return requested;
        }
        return static_cast<uint32_t>(std::min<size_t>(entry.centres.size(), requested));
    }

    bool needsShortfallWarning(const FractureCentres& entry, uint32_t requested)
    {
        return !entry.shortfallReported && !isMissingFractureData(entry.status) && requested > 1 &&
               entry.centres.size() < requested;
    }

    std::string_view describe(FractureCentresStatus status)
    {
        switch (status)
        {
        case FractureCentresStatus::Loaded:         return "fracture data read";
        case FractureCentresStatus::NoAssetPath:    return "the fracture asset reference resolves to no path";
        case FractureCentresStatus::MetaMissing:    return "no .vfmeta beside it, neither in the .vfpak nor on disk";
        case FractureCentresStatus::MetaUnreadable: return "its .vfmeta could not be read";
        case FractureCentresStatus::NoFractureData: return "its .vfmeta has no fracture data";
        }
        return "unknown";
    }
}
