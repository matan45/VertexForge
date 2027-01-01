#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <asset/AssetRef.hpp>
#include <resource/AssetTypes.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

// VK-1970: every AssetRef that was resolved before a move kept the old path until the scene was loaded again.
namespace
{
    namespace fs = std::filesystem;
    using asset::AssetDatabase;
    using asset::AssetGUID;
    using asset::AssetRef;
    using resource::AssetType;

    // What is loaded of it is another test's: every AssetRef keeps a pointer into the database.
    struct EmptyDatabase
    {
        AssetDatabase& db = AssetDatabase::instance();

        EmptyDatabase()
        {
            db.clear();
            db.publishPathChanges();
        }
        ~EmptyDatabase()
        {
            db.clear();
            db.publishPathChanges();
        }

        AssetRef add(uint64_t guid, const std::string& path) const
        {
            db.registerAssetWithGUID(AssetGUID::fromValue(guid), path, AssetType::Mesh);
            return AssetRef::fromGUID(AssetGUID::fromValue(guid));
        }
    };

    static_assert(std::is_trivially_copyable_v<AssetRef>);
}

TEST_SUITE("AssetRefPaths")
{
    TEST_CASE("VK-1970: a reference gives the new path once the changes are published")
    {
        const EmptyDatabase empty;
        const AssetRef rock = empty.add(0x1970a1, "C:/VK1970/props/rock.vfMesh");
        const std::string& before = rock.resolve();
        CHECK(before == "C:/VK1970/props/rock.vfMesh");
        const AssetRef copy = rock;

        REQUIRE(empty.db.updatePath(rock.getGUID(), "C:/VK1970/art/rock.vfMesh"));
        CHECK(rock.resolve() == "C:/VK1970/props/rock.vfMesh"); // one path for the whole frame
        CHECK(empty.db.getPath(rock.getGUID()) == "C:/VK1970/art/rock.vfMesh");

        const auto changes = empty.db.publishPathChanges();
        REQUIRE(changes.size() == 1);
        CHECK((changes[0].guid == rock.getGUID()));
        CHECK((changes[0].type == AssetType::Mesh));
        CHECK(changes[0].oldPath == "C:/VK1970/props/rock.vfMesh");
        CHECK(changes[0].newPath == "C:/VK1970/art/rock.vfMesh");
        CHECK(rock.resolve() == "C:/VK1970/art/rock.vfMesh");
        CHECK(copy.resolve() == "C:/VK1970/art/rock.vfMesh");
        CHECK(before == "C:/VK1970/props/rock.vfMesh"); // the text that somebody still reads

        CHECK(empty.db.publishPathChanges().empty());
    }

    TEST_CASE("VK-1970: a change names what a cache can know")
    {
        const EmptyDatabase empty;
        SUBCASE("nobody has asked for the asset")
        {
            const AssetRef rock = empty.add(0x1970a2, "C:/VK1970/a2.vfMesh");
            empty.db.updatePath(rock.getGUID(), "C:/VK1970/b2.vfMesh");
            CHECK(empty.db.publishPathChanges().empty());
        }
        SUBCASE("somebody has, only since the move")
        {
            const AssetRef rock = empty.add(0x1970b2, "C:/VK1970/a3.vfMesh");
            empty.db.updatePath(rock.getGUID(), "C:/VK1970/b3.vfMesh");
            CHECK(rock.resolve() == "C:/VK1970/b3.vfMesh"); // its first look at the database
            const auto changes = empty.db.publishPathChanges();
            REQUIRE(changes.size() == 1);
            CHECK(changes[0].oldPath == "C:/VK1970/a3.vfMesh");
            CHECK(changes[0].newPathWasShown);
        }
        SUBCASE("the new place was another asset's")
        {
            const AssetRef first = empty.add(0x1970b3, "C:/VK1970/a4.vfMesh");
            first.resolve();
            const AssetRef second = empty.add(0x1970b4, "C:/VK1970/b4.vfMesh");
            empty.db.updatePath(first.getGUID(), "C:/VK1970/c4.vfMesh");
            empty.db.updatePath(second.getGUID(), "C:/VK1970/a4.vfMesh");
            const auto changes = empty.db.publishPathChanges();
            REQUIRE(changes.size() == 2);
            for (const asset::AssetPathChange& change : changes)
                CHECK(change.newPathWasShown == (change.guid == second.getGUID()));
        }
    }

    TEST_CASE("VK-1970: a move that is undone in the same frame changes nothing")
    {
        const EmptyDatabase empty;
        const AssetRef rock = empty.add(0x1970a3, "C:/VK1970/a.vfMesh");
        rock.resolve();
        empty.db.updatePath(rock.getGUID(), "C:/VK1970/b.vfMesh");
        SUBCASE("moved back")
        {
            empty.db.updatePath(rock.getGUID(), "C:/VK1970/a.vfMesh");
        }
        SUBCASE("registered again")
        {
            empty.add(0x1970a3, "C:/VK1970/a.vfMesh");
        }
        CHECK(empty.db.publishPathChanges().empty());
        CHECK(rock.resolve() == "C:/VK1970/a.vfMesh");
        CHECK_FALSE(empty.db.getMovedGUID("C:/VK1970/a.vfMesh").has_value());
    }

    TEST_CASE("VK-1970: an asset that a new scan finds elsewhere is followed")
    {
        const EmptyDatabase empty;
        const AssetRef rock = empty.add(0x1970a4, "C:/VK1970/a.vfMesh");
        rock.resolve();
        empty.add(0x1970a4, "C:/VK1970/b.vfMesh");
        CHECK(empty.db.publishPathChanges().size() == 1);
        CHECK(rock.resolve() == "C:/VK1970/b.vfMesh");
    }

    TEST_CASE("VK-1970: a deleted asset keeps its path, and comes back with it")
    {
        const EmptyDatabase empty;
        const AssetRef rock = empty.add(0x1970a5, "C:/VK1970/a.vfMesh");
        rock.resolve();
        empty.db.unregisterAsset(rock.getGUID());
        CHECK(empty.db.publishPathChanges().empty());
        CHECK(rock.resolve() == "C:/VK1970/a.vfMesh");
        empty.add(0x1970a5, "C:/VK1970/a.vfMesh");
        CHECK(empty.db.publishPathChanges().empty());
        CHECK(rock.resolve() == "C:/VK1970/a.vfMesh");

        empty.db.updatePath(rock.getGUID(), "C:/VK1970/b.vfMesh");
        empty.db.publishPathChanges();
        CHECK(rock.resolve() == "C:/VK1970/b.vfMesh");
    }

    TEST_CASE("VK-1970: a new reference to a deleted asset gives its copy at once, the older ones follow")
    {
        const EmptyDatabase empty;
        const AssetRef before = empty.add(0x1970ac, "C:/VK1970/a.vfMesh");
        before.resolve();
        empty.db.unregisterAsset(before.getGUID());
        const AssetRef after = AssetRef::fromGUID(before.getGUID());
        CHECK(after.resolve().empty());

        empty.add(0x1970ac, "C:/VK1970/copy.vfMesh");
        CHECK(after.resolve() == "C:/VK1970/copy.vfMesh");
        CHECK(before.resolve() == "C:/VK1970/a.vfMesh");
        SUBCASE("the copy stays")
        {
            const auto changes = empty.db.publishPathChanges();
            REQUIRE(changes.size() == 1);
            CHECK(changes[0].oldPath == "C:/VK1970/a.vfMesh");
            CHECK(before.resolve() == "C:/VK1970/copy.vfMesh");
        }
        SUBCASE("the delete is undone in the same frame")
        {
            empty.add(0x1970ac, "C:/VK1970/a.vfMesh");
            CHECK(empty.db.publishPathChanges().empty());
            CHECK(before.resolve() == "C:/VK1970/a.vfMesh");
            CHECK(after.resolve() == "C:/VK1970/a.vfMesh");
        }
    }

    TEST_CASE("VK-1970: a reference made after a scan did not find the asset any more has no path")
    {
        const EmptyDatabase empty;
        const fs::path top = fs::temp_directory_path() / "VertexForge_VK1970_GoneAtScan";
        std::error_code ec;
        fs::remove_all(top, ec);
        fs::create_directories(top);
        REQUIRE(empty.db.rebuildFromMetaFiles(top.string()));
        const AssetRef before = empty.add(0x1970ad, (top / "a.vfMesh").string());
        const std::string path = before.resolve();
        REQUIRE(empty.db.rebuildFromMetaFiles(top.string()));
        CHECK(before.resolve() == path);
        CHECK(AssetRef::fromGUID(before.getGUID()).resolve().empty());
        fs::remove_all(top, ec);
    }

    TEST_CASE("a reference to an unknown asset finds it once it is registered")
    {
        const EmptyDatabase empty;
        const AssetRef rock = AssetRef::fromGUID(AssetGUID::fromValue(0x1970a6));
        CHECK(rock.resolve().empty());
        empty.add(0x1970a6, "C:/VK1970/a.vfMesh");
        CHECK(rock.resolve() == "C:/VK1970/a.vfMesh"); // at once: it had no path before
        CHECK(empty.db.publishPathChanges().empty());

        CHECK(AssetRef().resolve().empty());
    }

    TEST_CASE("VK-1970: a reference with a path of its own keeps it")
    {
        const EmptyDatabase empty;
        const AssetRef known = empty.add(0x1970a7, "C:/VK1970/a.vfMesh");
        const AssetRef own = AssetRef::fromGUIDAndPath(known.getGUID(), "C:/VK1970/saved/a.vfMesh");
        CHECK((own == known));
        CHECK(own.resolve() == "C:/VK1970/saved/a.vfMesh");
        empty.db.updatePath(known.getGUID(), "C:/VK1970/b.vfMesh");
        empty.db.publishPathChanges();
        CHECK(own.resolve() == "C:/VK1970/saved/a.vfMesh");
        CHECK(known.resolve() == "C:/VK1970/b.vfMesh");

        // Without a path it is an ordinary one.
        CHECK(AssetRef::fromGUIDAndPath(known.getGUID(), "").resolve() == "C:/VK1970/b.vfMesh");
    }

    // Two copies of one project hold the same GUIDs.
    TEST_CASE("VK-1970: another project does not give the paths of the last one")
    {
        const EmptyDatabase empty;
        const fs::path top = fs::temp_directory_path() / "VertexForge_VK1970_TwoProjects";
        std::error_code ec;
        fs::remove_all(top, ec);
        const AssetGUID guid = AssetGUID::fromValue(0x1970a8);
        for (const char* project : {"first", "second"})
        {
            const fs::path mesh = top / project / "rock.vfMesh";
            fs::create_directories(mesh.parent_path());
            std::ofstream(mesh) << "mesh";
            asset::AssetMetadata metadata;
            metadata.guid = guid;
            metadata.type = AssetType::Mesh;
            REQUIRE(asset::AssetMetadataSerializer::save(metadata, asset::AssetMetadataSerializer::getMetaPath(mesh)));
        }

        const AssetRef rock = AssetRef::fromGUID(guid);
        REQUIRE(empty.db.rebuildFromMetaFiles((top / "first").string()));
        CHECK(rock.resolve() == (top / "first/rock.vfMesh").generic_string());
        REQUIRE(empty.db.rebuildFromMetaFiles((top / "first").string()));
        CHECK(empty.db.publishPathChanges().empty());

        REQUIRE(empty.db.rebuildFromMetaFiles((top / "second").string()));
        CHECK(rock.resolve() == (top / "second/rock.vfMesh").generic_string());
        CHECK(empty.db.publishPathChanges().empty()); // it did not move

        empty.db.clear();
        CHECK(rock.resolve().empty());
        fs::remove_all(top, ec);
    }

    // Files name the old path until they are rewritten, and what is loaded does until it is read again.
    TEST_CASE("VK-1970: the old path of a move names the asset until another one is there")
    {
        const EmptyDatabase empty;
        const std::string oldPath = "C:/VK1970/nowhere/rock.vfMesh";
        const AssetRef rock = empty.add(0x1970a9, oldPath);
        empty.db.updatePath(rock.getGUID(), "C:/VK1970/elsewhere/rock.vfMesh");
        CHECK_FALSE(empty.db.getGUID(oldPath).has_value());
        CHECK((AssetRef::fromPath("c:\\vk1970\\nowhere\\rock.vfMesh") == rock));
        CHECK(empty.db.getAssetCount() == 1); // no second asset

        empty.db.publishPathChanges();
        CHECK((AssetRef::fromPath(oldPath) == rock));

        empty.db.updatePath(rock.getGUID(), "C:/VK1970/third/rock.vfMesh");
        SUBCASE("a new asset")
        {
            empty.add(0x1970aa, oldPath);
            CHECK_FALSE(empty.db.getMovedGUID(oldPath).has_value());
            CHECK((empty.db.getMovedGUID("C:/VK1970/elsewhere/rock.vfMesh") == rock.getGUID()));
        }
        SUBCASE("deleted")
        {
            empty.db.unregisterAsset(rock.getGUID());
            CHECK_FALSE(empty.db.getMovedGUID(oldPath).has_value());
        }
        SUBCASE("another project")
        {
            empty.db.clear();
            CHECK_FALSE(empty.db.getMovedGUID(oldPath).has_value());
        }
    }

    // A scene with a missing asset asks for it in every frame, and each question read every .vfmeta of the project.
    TEST_CASE("VK-1970: a missing asset is looked for again only once something was registered")
    {
        const EmptyDatabase empty;
        const fs::path top = fs::temp_directory_path() / "VertexForge_VK1970_Missing";
        std::error_code ec;
        fs::remove_all(top, ec);
        fs::create_directories(top);
        const auto appear = [&top](uint64_t guid, const char* name)
        {
            asset::AssetMetadata metadata;
            metadata.guid = AssetGUID::fromValue(guid);
            metadata.type = AssetType::Mesh;
            REQUIRE(asset::AssetMetadataSerializer::save(metadata,
                                                         asset::AssetMetadataSerializer::getMetaPath(top / name)));
        };
        REQUIRE(empty.db.rebuildFromMetaFiles(top.string()));
        const AssetRef first = AssetRef::fromGUID(AssetGUID::fromValue(0x1970e1));
        const AssetRef second = AssetRef::fromGUID(AssetGUID::fromValue(0x1970e2));
        CHECK(first.resolve().empty());
        appear(0x1970e1, "first.vfMesh");
        appear(0x1970e2, "second.vfMesh");
        appear(0x1970e3, "third.vfMesh");
        CHECK(first.resolve().empty()); // it did not look

        empty.add(0x1970e4, (top / "import.vfMesh").string());
        CHECK(first.resolve() == (top / "first.vfMesh").generic_string());
        CHECK(second.resolve() == (top / "second.vfMesh").generic_string());
        CHECK(empty.db.getAssetCount() == 3);

        // Deleted since the scan.
        fs::remove(asset::AssetMetadataSerializer::getMetaPath(top / "third.vfMesh"));
        CHECK(AssetRef::fromGUID(AssetGUID::fromValue(0x1970e3)).resolve().empty());
        CHECK(empty.db.getAssetCount() == 3);
        fs::remove_all(top, ec);
    }

    // Frame tasks share references, and copy them.
    TEST_CASE("VK-1838: only the first resolve writes to a reference, also when the asset is missing")
    {
        const EmptyDatabase empty;
        const AssetRef clip = AssetRef::fromGUID(AssetGUID::fromValue(0x1970ae));
        const auto bytes = [&clip] { return std::bit_cast<std::array<std::byte, sizeof(AssetRef)>>(clip); };
        const auto unresolved = bytes();
        CHECK(clip.resolve().empty());
        const auto resolved = bytes();
        CHECK((resolved != unresolved));

        CHECK(clip.resolve().empty());
        CHECK((bytes() == resolved));
        empty.add(0x1970ae, "C:/VK1970/a.vfAnim");
        CHECK(clip.resolve() == "C:/VK1970/a.vfAnim");
        CHECK((bytes() == resolved));
        empty.db.updatePath(clip.getGUID(), "C:/VK1970/b.vfAnim");
        empty.db.publishPathChanges();
        CHECK(clip.resolve() == "C:/VK1970/b.vfAnim");
        CHECK((bytes() == resolved));
        empty.db.unregisterAsset(clip.getGUID());
        CHECK(clip.resolve() == "C:/VK1970/b.vfAnim");
        CHECK((bytes() == resolved));
    }

    TEST_CASE("VK-1838: threads may look up one reference to a missing asset while it is registered")
    {
        const EmptyDatabase empty;
        std::atomic<uint64_t> wrong = 0;
        for (uint64_t round = 0; round < 50; ++round)
        {
            const AssetRef clip = AssetRef::fromGUID(AssetGUID::fromValue(0x19700000 + round));
            std::atomic<int> looking = 0;
            std::vector<std::thread> readers;
            for (int i = 0; i < 8; ++i)
            {
                readers.emplace_back([&]
                {
                    const std::string* path = &clip.resolve();
                    ++looking;
                    while (path->empty())
                        path = &clip.resolve();
                    if (*path != "C:/VK1970/late.vfAnim")
                        ++wrong;
                });
            }
            while (looking < 8)
                std::this_thread::yield();
            empty.add(clip.getGUID().getValue(), "C:/VK1970/late.vfAnim");
            for (std::thread& reader : readers)
                reader.join();
        }
        CHECK(wrong == 0);
    }

    TEST_CASE("VK-1970: threads that resolve one reference while paths are published see a whole path")
    {
        const EmptyDatabase empty;
        const AssetRef rock = empty.add(0x1970ab, "C:/VK1970/0/rock.vfMesh");
        std::atomic<bool> stop = false;
        std::atomic<uint64_t> wrong = 0;
        std::vector<std::thread> readers;
        for (int i = 0; i < 8; ++i)
        {
            readers.emplace_back([&]
            {
                while (!stop.load())
                {
                    const std::string& path = rock.resolve();
                    if (!path.starts_with("C:/VK1970/") || !path.ends_with("/rock.vfMesh"))
                        ++wrong;
                }
            });
        }
        for (int i = 1; i <= 2000; ++i)
        {
            empty.db.updatePath(rock.getGUID(), "C:/VK1970/" + std::to_string(i) + "/rock.vfMesh");
            empty.db.publishPathChanges();
        }
        stop = true;
        for (std::thread& reader : readers)
            reader.join();
        CHECK(wrong == 0);
        CHECK(rock.resolve() == "C:/VK1970/2000/rock.vfMesh");
    }
}
