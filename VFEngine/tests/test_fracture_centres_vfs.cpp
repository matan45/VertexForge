#include <doctest.h>

#include "test_packed_game_folder.hpp"

#include <impl/destruction/FractureCentres.hpp>
#include <asset/AssetGUID.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <resource/VirtualFileSystem.hpp>

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <initializer_list>
#include <string>

// VK-1842: DestructionServiceImpl reads a fracture mesh's fragment centres from its .vfmeta.
// AssetMetadataSerializer::load returned nothing unless std::filesystem::exists found the file, although it reads
// through the VirtualFileSystem, so a shipped game never saw the copy the exporter packs into the .vfpak, and every
// fragment spawned at the source's origin without a word. load now asks the VirtualFileSystem, and
// services::destruction_internal::loadFractureCentres tells the missing cases apart so the service can log them. Each
// case runs in a temporary game folder whose .vfpak holds the only copy (test_packed_game_folder.hpp).

namespace
{
    namespace fs = std::filesystem;
    namespace dsi = services::destruction_internal;
    using packed_game::PackedGameFolder;

    // The .vfmeta of a two-piece fracture mesh whose fragment centres are (1, 0, 0) and (0, 2, 0).
    std::string twoPieceFractureMeta()
    {
        nlohmann::json fragments = nlohmann::json::array();
        fragments.push_back(nlohmann::json::object(
            {{"centerOfMass", nlohmann::json::array({1.0f, 0.0f, 0.0f})}, {"volume", 1.0f}}));
        fragments.push_back(nlohmann::json::object(
            {{"centerOfMass", nlohmann::json::array({0.0f, 2.0f, 0.0f})}, {"volume", 1.0f}}));
        nlohmann::json meta;
        meta["guid"] = asset::AssetGUID::generate().toString();
        meta["type"] = "Mesh";
        meta["fractureData"] = nlohmann::json::object({{"fragmentCount", 2}, {"fragments", fragments}});
        return meta.dump();
    }
}

TEST_SUITE("FractureCentresVfs")
{
    TEST_CASE("VK-1842: AssetMetadataSerializer::load reads a .vfmeta that only the .vfpak holds")
    {
        const std::string key = "Assets/Meshes/rock_fractured.vfMesh.vfmeta";
        PackedGameFolder game(L"VertexForge_VK1842_SerializerLoad", {{key, twoPieceFractureMeta()}});
        REQUIRE(resource::VirtualFileSystem::instance().isArchiveMode());
        CHECK_FALSE(fs::exists(key)); // no loose copy: before VK-1842, load returned nothing here

        const auto byKey = asset::AssetMetadataSerializer::load(key);
        REQUIRE(byKey.has_value());
        REQUIRE(byKey->fractureData.has_value());
        REQUIRE(byKey->fractureData->fragments.size() == 2);
        CHECK(byKey->fractureData->fragments[1].centerOfMass.y == doctest::Approx(2.0f));

        // An absolute path inside the .vfpak's folder maps to the same key (VK-1726, resource::archiveKeyFor).
        const auto byAbsolutePath = asset::AssetMetadataSerializer::load(fs::current_path() / key);
        REQUIRE(byAbsolutePath.has_value());
        REQUIRE(byAbsolutePath->fractureData.has_value());
        CHECK(byAbsolutePath->fractureData->fragments.size() == 2);
    }

    TEST_CASE("VK-1842: loadFractureCentres reads the packed centres and tells each missing case apart")
    {
        nlohmann::json plainMeta;
        plainMeta["guid"] = asset::AssetGUID::generate().toString();
        plainMeta["type"] = "Mesh";
        PackedGameFolder game(L"VertexForge_VK1842_FractureCentres",
                              {{"Assets/Meshes/rock_fractured.vfMesh.vfmeta", twoPieceFractureMeta()},
                               {"Assets/Meshes/plain.vfMesh.vfmeta", plainMeta.dump()},
                               {"Assets/Meshes/broken.vfMesh.vfmeta", "{bad json"}});
        REQUIRE(resource::VirtualFileSystem::instance().isArchiveMode());

        const dsi::FractureCentres loaded = dsi::loadFractureCentres("Assets/Meshes/rock_fractured.vfMesh");
        CHECK(loaded.status == dsi::FractureCentresStatus::Loaded);
        REQUIRE(loaded.centres.size() == 2);
        CHECK(loaded.centres[0].x == doctest::Approx(1.0f));
        CHECK(loaded.centres[0].y == doctest::Approx(0.0f));
        CHECK(loaded.centres[1].x == doctest::Approx(0.0f));
        CHECK(loaded.centres[1].y == doctest::Approx(2.0f));
        CHECK_FALSE(loaded.shortfallReported);

        const dsi::FractureCentres plain = dsi::loadFractureCentres("Assets/Meshes/plain.vfMesh");
        CHECK(plain.status == dsi::FractureCentresStatus::NoFractureData);
        CHECK(plain.centres.empty());

        CHECK(dsi::loadFractureCentres("Assets/Meshes/broken.vfMesh").status ==
              dsi::FractureCentresStatus::MetaUnreadable);
        CHECK(dsi::loadFractureCentres("Assets/Meshes/missing.vfMesh").status ==
              dsi::FractureCentresStatus::MetaMissing);
        CHECK(dsi::loadFractureCentres("").status == dsi::FractureCentresStatus::NoAssetPath);
    }

    TEST_CASE("VK-1844: a break spawns no more fragments than the mesh has centres")
    {
        dsi::FractureCentres twoCentres;
        twoCentres.centres = {glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 2.0f, 0.0f)};
        CHECK(dsi::spawnableFragments(twoCentres, 1) == 1);
        CHECK(dsi::spawnableFragments(twoCentres, 2) == 2);
        CHECK(dsi::spawnableFragments(twoCentres, 100) == 2);

        // Without centres nobody knows how many pieces there are.
        dsi::FractureCentres missing;
        missing.status = dsi::FractureCentresStatus::MetaMissing;
        CHECK(dsi::spawnableFragments(missing, 7) == 7);
        dsi::FractureCentres plain;
        plain.status = dsi::FractureCentresStatus::NoFractureData;
        CHECK(dsi::spawnableFragments(plain, 7) == 7);
    }

    TEST_CASE("VK-1842: a shortfall warns once, for read data, more than one fragment and fewer centres")
    {
        dsi::FractureCentres twoCentres;
        twoCentres.centres = {glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 2.0f, 0.0f)};
        CHECK_FALSE(dsi::needsShortfallWarning(twoCentres, 1));
        CHECK_FALSE(dsi::needsShortfallWarning(twoCentres, 2));
        CHECK(dsi::needsShortfallWarning(twoCentres, 3));
        twoCentres.shortfallReported = true;
        CHECK_FALSE(dsi::needsShortfallWarning(twoCentres, 3));

        // A mesh without fracture data spawned whole needs no centre; asked for pieces, it warns.
        dsi::FractureCentres plain;
        plain.status = dsi::FractureCentresStatus::NoFractureData;
        CHECK_FALSE(dsi::isMissingFractureData(plain.status));
        CHECK_FALSE(dsi::needsShortfallWarning(plain, 1));
        CHECK(dsi::needsShortfallWarning(plain, 2));

        CHECK_FALSE(dsi::isMissingFractureData(dsi::FractureCentresStatus::Loaded));
        // Missing data is an error of its own (DestructionServiceImpl), never also a shortfall warning.
        for (const dsi::FractureCentresStatus status :
             {dsi::FractureCentresStatus::NoAssetPath, dsi::FractureCentresStatus::MetaMissing,
              dsi::FractureCentresStatus::MetaUnreadable})
        {
            CHECK(dsi::isMissingFractureData(status));
            dsi::FractureCentres missing;
            missing.status = status;
            CHECK_FALSE(dsi::needsShortfallWarning(missing, 2));
        }
    }
}
