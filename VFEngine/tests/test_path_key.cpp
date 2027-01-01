#include <doctest.h>
#include <archive/VFPakReader.hpp>
#include <archive/VFPakWriter.hpp>
#include <asset/AssetDatabase.hpp>
#include <asset/AssetRef.hpp>
#include <resource/PathKey.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

// VK-1972: Windows ignores the case of a path, so the asset database and the .vfpak reader do too.
namespace
{
    namespace fs = std::filesystem;

    struct Folder
    {
        fs::path root;

        explicit Folder(const char* name) : root(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root);
        }

        ~Folder()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;

        fs::path pak(const std::vector<std::pair<std::string, std::string>>& entries) const
        {
            const fs::path path = root / "Game.vfpak";
            archive::VFPakWriter writer;
            REQUIRE(writer.create(path));
            for (const auto& [key, content] : entries)
                REQUIRE(writer.addMemory(key, content.data(), content.size(), archive::CompressionType::None));
            REQUIRE(writer.finalize());
            return path;
        }
    };

    std::string readText(const archive::VFPakReader& reader, const std::string& path)
    {
        const std::vector<uint8_t> bytes = reader.readEntry(path);
        return {bytes.begin(), bytes.end()};
    }

    struct EmptyDatabase
    {
        EmptyDatabase() { asset::AssetDatabase::instance().clear(); }
        ~EmptyDatabase() { asset::AssetDatabase::instance().clear(); }
    };
}

TEST_SUITE("PathKey")
{
    TEST_CASE("VK-1972: a folded key ignores the slash and ASCII case only")
    {
        CHECK(resource::foldedPathKey("Assets\\Rocks/BIG.vfMesh") == "assets/rocks/big.vfmesh");
        CHECK(resource::foldedPathKey("").empty());
        CHECK(resource::foldedPathKey("a/@[`{") == "a/@[`{"); // the neighbours of A-Z and a-z
        // U+00C4, a capital A with dots, in UTF-8.
        CHECK(resource::foldedPathKey("\xC3\x84.vfMesh") == "\xC3\x84.vfmesh");
    }

    TEST_CASE("VK-1972: the archive finds an entry in another case")
    {
        const Folder folder("VertexForge_VK1972_Pak");
        archive::VFPakReader reader;

        SUBCASE("the reference is spelled differently from the file")
        {
            REQUIRE(reader.open(folder.pak({{"Assets/Rock.vfImage", "rock"}, {"Assets/wood.vfMat", "wood"}})));
            for (const char* path : {"Assets/Rock.vfImage", "assets/rock.vfimage", "ASSETS\\ROCK.VFIMAGE"})
            {
                CAPTURE(path);
                CHECK(reader.contains(path));
                CHECK(readText(reader, path) == "rock");
                const auto location = reader.getEntryLocation(path);
                REQUIRE(location.has_value());
                CHECK(location->size == 4);
                const archive::VFPakEntry* entry = reader.getEntry(path);
                REQUIRE(entry != nullptr);
                CHECK(entry->path == "Assets/Rock.vfImage"); // the archive keeps its spelling
            }
            CHECK_FALSE(reader.contains("Assets/Rock2.vfImage"));
            CHECK_FALSE(reader.contains("Rock.vfImage"));
        }
        SUBCASE("the exact spelling wins")
        {
            REQUIRE(reader.open(folder.pak({{"a/Rock.vfMat", "first"}, {"a/rock.vfMat", "second"}})));
            CHECK(readText(reader, "a/Rock.vfMat") == "first");
            CHECK(readText(reader, "a/rock.vfMat") == "second");
            CHECK(readText(reader, "a/ROCK.vfMat") == "first");
        }
        SUBCASE("a name that was changed in the file is still refused, also when only its case changed")
        {
            const fs::path pak = folder.pak({{"Assets/Rock.vfImage", "content"}});
            std::string bytes;
            {
                std::ifstream in(pak, std::ios::binary);
                bytes.assign(std::istreambuf_iterator<char>(in), {});
            }
            const size_t at = bytes.find("Assets/Rock.vfImage");
            REQUIRE(at != std::string::npos);
            bytes[at + 7] = 'r';
            {
                std::ofstream out(pak, std::ios::binary | std::ios::trunc);
                out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            }
            CHECK_FALSE(reader.open(pak));
        }
    }

    TEST_CASE("VK-1972: the database finds an asset in another case and keeps the spelling on disk")
    {
        const EmptyDatabase empty;
        auto& db = asset::AssetDatabase::instance();
        const std::string path = "C:/VertexForge_VK1972/Assets/Rock.vfMesh";
        const std::string shouted = "C:/VERTEXFORGE_VK1972/ASSETS/ROCK.VFMESH";
        const auto guid = db.registerAsset(path, resource::AssetType::Mesh);

        CHECK((db.getGUID(shouted) == guid));
        CHECK((db.getGUID("C:\\vertexforge_vk1972\\assets\\rock.vfMesh") == guid));
        CHECK((db.getOwnGUID(shouted) == guid));
        CHECK_FALSE(db.getGUID("C:/VertexForge_VK1972/Assets/Rock2.vfMesh").has_value());
        CHECK((db.registerAsset(shouted, resource::AssetType::Mesh) == guid)); // no second asset
        CHECK((asset::AssetRef::fromPath(shouted).getGUID() == guid));
        CHECK(db.getAssetCount() == 1);
        CHECK(db.getPath(guid).value_or("") == path);

        SUBCASE("a rename that only changes the case")
        {
            CHECK(db.updatePath(guid, shouted));
            CHECK(db.getPath(guid).value_or("") == shouted);
            CHECK((db.getGUID(path) == guid));
        }
        SUBCASE("a move forgets the old path in every case")
        {
            CHECK(db.updatePath(guid, "C:/VertexForge_VK1972/Other/Rock.vfMesh"));
            CHECK_FALSE(db.getGUID(path).has_value());
            CHECK_FALSE(db.getGUID(shouted).has_value());
            CHECK((db.getGUID("c:/vertexforge_vk1972/other/rock.vfmesh") == guid));
        }
        SUBCASE("the asset's own path is no extra path")
        {
            CHECK_FALSE(db.addPath(guid, shouted));
            CHECK(db.addPath(guid, "C:/VertexForge_VK1972/Assets/Copy.vfMesh"));
            db.forgetExtraPathsAt("c:/vertexforge_vk1972/assets");
            CHECK((db.getGUID(path) == guid));
            CHECK_FALSE(db.getGUID("C:/VertexForge_VK1972/Assets/Copy.vfMesh").has_value());
        }
        SUBCASE("the index keeps it")
        {
            const Folder folder("VertexForge_VK1972_Index");
            REQUIRE(db.saveIndex(folder.root.string()));
            const auto index = asset::AssetDatabase::readIndex(folder.root.string());
            REQUIRE(index.size() == 1);
            CHECK(index[0].path == path);
        }
    }
}
