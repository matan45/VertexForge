#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include <animator/AnimatorAsset.hpp>
#include <config/EditorThemeStorage.hpp>
#include <export/ExportManifest.hpp>
#include <foliage/FoliageSerializer.hpp>
#include <material/MaterialAsset.hpp>
#include <material/MaterialInstanceAsset.hpp>
#include <material/ToonProfileAsset.hpp>
#include <navigation/NavmeshSerializer.hpp>
#include <physics/PhysicsAnimationAsset.hpp>
#include <retargeting/RetargetAsset.hpp>
#include <serialization/InputMappingSerialization.hpp>
#include <terrain/TerrainMaterialAsset.hpp>
#include <terrain/TerrainSurfaceMaskAsset.hpp>
#include <terrain/TerrainWeightMapAsset.hpp>
#include <ui/UIThemeSerialization.hpp>
#include <vegetation/ScatterProfileSerialization.hpp>
#include <vegetation/VegetationSerializer.hpp>
#include <vfx/VFXAsset.hpp>
#include <vfx/VFXSequenceAsset.hpp>
#include <water/OceanSerializer.hpp>

#include <algorithm>
#include <cctype>
#include <functional>

// VK-1938: the editor emptied an authored file before it wrote the new text, so a full disk or a crash left half a
// scene or material. Now each save replaces the file whole, or fails, says so and leaves the old one.

namespace
{
    namespace fs = std::filesystem;

    struct Writer
    {
        const char* fileName;
        bool isText;
        std::function<bool(const std::string& path)> save;
    };

    std::vector<Writer> writers()
    {
        return {
            {"a.vfMat", true, [](const std::string& p) { return material::MaterialAsset::save(p, material::MaterialAsset::createDefault()); }},
            {"a.vfMatInstance", true, [](const std::string& p)
            {
                return material::MaterialInstanceAsset::save(p, material::MaterialInstanceAsset::createDefault("a", {}));
            }},
            {"a.vfToon", true, [](const std::string& p) { return material::ToonProfileAsset::save(p, {}); }},
            {"a.vfAnimator", true, [](const std::string& p) { return animator::AnimatorAsset::save(p, animator::AnimatorAsset::createDefault()); }},
            {"a.vfVFX", true, [](const std::string& p) { return vfx::VFXAsset::save(p, vfx::VFXAsset::createDefault()); }},
            {"a.vfVFXSequence", true, [](const std::string& p)
            {
                return vfx::VFXSequenceAsset::save(vfx::VFXSequenceAsset::createDefault(), p);
            }},
            {"a.vfTerrainMat", true, [](const std::string& p)
            {
                return terrain::TerrainMaterialAsset::save(p, terrain::TerrainMaterialAsset::createDefault());
            }},
            {"a.vfPhysAnim", true, [](const std::string& p) { return physics::PhysicsAnimationAsset::save(p, {}); }},
            {"a.vfTheme", true, [](const std::string& p) { return utilities::ui::UIThemeSerialization::saveToFile({}, p); }},
            {"a.vfRig", true, [](const std::string& p) { return retargeting::HumanoidRigAsset::save(p, {}); }},
            {"a.vfScatterProfile", true, [](const std::string& p) { return vegetation::saveScatterProfileFile(p, {}); }},
            {"foliage_palette.json", true, [](const std::string& p)
            {
                return foliage::FoliageSerializer::saveFoliagePalette(p, std::vector<foliage::FoliageType>(1));
            }},
            {"a.vfBillboard", true, [](const std::string& p)
            {
                return vegetation::VegetationSerializer::saveBillboardPalette(
                    p, std::vector<vegetation::BillboardPaletteEntry>(1));
            }},
            {"a.vfOcean", true, [](const std::string& p) { return ocean::OceanSerializer::save(p, {}); }},
            {"theme.json", true, [](const std::string& p)
            {
                config::EditorTheme theme;
                theme.name = "theme";
                return config::EditorThemeStorage::save(fs::path(p).parent_path().string(), theme);
            }},
            {"manifest.json", true, [](const std::string& p) { return gameExport::ExportManifest{}.save(p); }},
            {"a.vfInput", true, [](const std::string& p) { return serialization::InputMappingSerialization::save({}, p); }},
            {"a.vfFoliage", false, [](const std::string& p)
            {
                return foliage::FoliageSerializer::saveFoliageInstances(p, std::vector<foliage::FoliageInstance>(3));
            }},
            {"a.vfVegInstances", false, [](const std::string& p)
            {
                return vegetation::VegetationSerializer::saveBillboardInstances(
                    p, std::vector<vegetation::BillboardInstance>(3));
            }},
            {"a.vfNavmesh", false, [](const std::string& p) { return navigation::NavmeshSerializer::save(p, {}, {}); }},
            {"a.vfWeights", false, [](const std::string& p)
            {
                return terrain::TerrainWeightMapAsset::save(p, {{terrain::TileCoord{}, terrain::TileWeightMapData{}}}, 2);
            }},
            {"mask.vfImage", false, [](const std::string& p)
            {
                return terrain::TerrainSurfaceMaskAsset::save(p, *terrain::TerrainSurfaceMaskAsset::createEmpty(64));
            }},
        };
    }

    std::string compact(std::string code)
    {
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("AuthoredFileWriters")
{
    TEST_CASE("VK-1938: a save replaces the file whole, or says why not and leaves the old one")
    {
        const fs::path dir = fs::temp_directory_path() / "VertexForge_VK1938_Authored";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);

        for (const Writer& writer : writers())
        {
            CAPTURE(std::string(writer.fileName));
            const fs::path path = dir / writer.fileName;
            REQUIRE(writer.save(path.string()));
            const std::string saved = repo_scan::readFile(path);
            REQUIRE_FALSE(saved.empty());
            if (writer.isText) // as std::ofstream wrote them
            {
                CHECK(std::ranges::count(saved, '\n') > 0);
                CHECK(std::ranges::count(saved, '\n') == std::ranges::count(saved, '\r'));
            }

            constexpr auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
            std::ofstream(path, std::ios::binary) << "the old file";
            fs::permissions(path, allWrite, fs::perm_options::remove);
            CHECK_FALSE(writer.save(path.string()));
            CHECK(repo_scan::readFile(path) == "the old file");
            fs::permissions(path, allWrite, fs::perm_options::add);

            const fs::path oldFile = dir / "old"; // a second name of the old file shows what a save does to it
            fs::create_hard_link(path, oldFile);
            CHECK(writer.save(path.string()));
            CHECK(repo_scan::readFile(path) != "the old file");
            CHECK(repo_scan::readFile(oldFile) == "the old file");
            fs::remove(oldFile);
        }
        CHECK(std::distance(fs::directory_iterator(dir), fs::directory_iterator()) ==
              static_cast<std::ptrdiff_t>(writers().size())); // no temporary file
        fs::remove_all(dir, ec);
    }

    TEST_CASE("VK-1938: no authored file is written in place")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        for (const char* file : {"utilities/serialization/SceneSerialization.cpp",
                                 "utilities/serialization/SceneSerializeDispatch.cpp",
                                 "utilities/serialization/BinarySceneSerialization.cpp",
                                 "utilities/serialization/PrefabSerializationIO.cpp",
                                 "utilities/serialization/ProjectSerialization.cpp",
                                 "utilities/material/MaterialAsset.cpp",
                                 "utilities/material/MaterialInstanceAsset.cpp",
                                 "utilities/material/ToonProfileAsset.cpp",
                                 "utilities/animator/AnimatorAssetSerialize.cpp",
                                 "utilities/vfx/VFXAsset.cpp",
                                 "utilities/vfx/VFXSequenceAsset.cpp",
                                 "utilities/terrain/TerrainMaterialAsset.cpp",
                                 "utilities/terrain/TerrainWeightMapAsset.cpp",
                                 "utilities/terrain/TerrainSurfaceMaskAsset.cpp",
                                 "utilities/physics/PhysicsAnimationAsset.cpp",
                                 "utilities/ui/UIThemeSerialization.cpp",
                                 "utilities/retargeting/RetargetAsset.cpp",
                                 "utilities/foliage/FoliageSerializer.cpp",
                                 "utilities/vegetation/VegetationSerializer.cpp",
                                 "utilities/vegetation/ScatterProfileSerialization.hpp",
                                 "utilities/navigation/NavmeshSerializer.cpp",
                                 "utilities/navigation/NavmeshTileCache.cpp",
                                 "utilities/water/OceanSerializer.cpp",
                                 "utilities/world/WorldDefinitionSerialization.cpp",
                                 "utilities/texture/OrmTexturePacker.cpp",
                                 "services/serialization/InputMappingSerialization.cpp",
                                 "services/impl/editor/EditorKeybindingServiceImpl.cpp",
                                 "import/types/ProceduralMeshWriter.cpp",
                                 "services/impl/save/SaveService.cpp",
                                 "utilities/resource/JsonSettingsFile.cpp",
                                 "utilities/config/EditorThemeStorage.cpp",
                                 "utilities/export/ExportManifest.cpp",
                                 "plugin/core/PluginManager.cpp",
                                 "editor/handlers/EditorLayoutManager.cpp",
                                 "editor/windows/config/PostProcessConfigWindowColorGrading.cpp",
                                 "editor/windows/contentbrowser/ContentBrowserModalsCreate.cpp",
                                 "editor/windows/terrain/TerrainMaterialEditorWindow.cpp",
                                 "editor/windows/world/WorldSectorWindowDataLayers.cpp"})
        {
            CAPTURE(std::string(file));
            const std::string code = compact(repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / file)));
            REQUIRE_FALSE(code.empty());
            CHECK((code.find("AtomicFileWriter") != std::string::npos));

            // An object, not the std::ofstream& of an AtomicFileWriter. The engine stamp of a project replaces the
            // file itself, from a temporary one.
            static const std::regex opensFile(R"(std::ofstream\w*[({](?!tempPath))");
            CHECK_FALSE(std::regex_search(code, opensFile));
        }
    }
}
