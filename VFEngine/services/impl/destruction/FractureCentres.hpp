#pragma once

#include <glm/glm.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// VK-1842: the fragment centres of a fracture mesh live in its .vfmeta (FractureMetadata::fragments[i].centerOfMass, in
// the source's local space). The fracture import re-centres every fragment's vertices on that point, so a fragment
// spawned without it sits at the source's origin. The .vfmeta is read through the VirtualFileSystem, so a shipped game
// finds the copy the exporter packs into the .vfpak ("*.vfmeta" is always included); std::filesystem::exists used to
// hide it. Pure loading and classification: DestructionServiceImpl caches one entry per fracture mesh and logs.
namespace services::destruction_internal
{
    enum class FractureCentresStatus : uint8_t
    {
        Loaded,         // the .vfmeta has fracture data (its fragment list may still be shorter than requested)
        NoAssetPath,    // the fracture asset reference resolved to no path
        MetaMissing,    // no .vfmeta beside the mesh, neither in the .vfpak nor on disk
        MetaUnreadable, // the .vfmeta exists but could not be read (AssetMetadataSerializer::load logged why)
        NoFractureData  // the .vfmeta has no fracture data: the mesh was not imported as a fracture
    };

    struct FractureCentres
    {
        std::vector<glm::vec3> centres; // fractureData.fragments[i].centerOfMass, in the source's local space
        FractureCentresStatus status = FractureCentresStatus::Loaded;
        bool shortfallReported = false; // the "fewer pieces than requested" warning went out for this entry
    };

    // Reads the .vfmeta beside `meshPath` through the VirtualFileSystem. Never throws, and logs nothing itself
    // (AssetMetadataSerializer::load still logs a .vfmeta it cannot read).
    FractureCentres loadFractureCentres(const std::string& meshPath);

    // The fracture data could not be read at all, so every fragment spawns at the source's origin.
    bool isMissingFractureData(FractureCentresStatus status);

    // VK-1844: how many of the `requested` fragments a break spawns: no more than the mesh has pieces, one centre each. A
    // fragment beyond them was a solid body that drew nothing. Without centres the number of pieces is unknown, so all.
    uint32_t spawnableFragments(const FractureCentres& entry, uint32_t requested);

    // Whether `entry` should warn that it holds fewer centres than the `requested` fragments: once per entry, only
    // when the data was read (missing data is reported on its own), and never for one fragment (a mesh spawned whole
    // needs no centre).
    bool needsShortfallWarning(const FractureCentres& entry, uint32_t requested);

    std::string_view describe(FractureCentresStatus status);
}
