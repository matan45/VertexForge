#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetRef.hpp>
#include <asset/PathMove.hpp>
#include <config/ProjectConfig.hpp>
#include <data/DTOs.hpp>
#include <events/EventDispatcher.hpp>
#include <events/asset/AssetDatabaseEvents.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/project/FileOperationsEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <events/project/SceneEvents.hpp>
#include <events/scene/SceneSettingsEvents.hpp>
#include <events/scripting/ScriptingEvents.hpp>
#include <impl/editor/EditorModeServiceImpl.hpp>
#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <impl/project/MoveRefusal.hpp>
#include <impl/project/ProjectServiceImpl.hpp>
#include <material/MaterialAsset.hpp>
#include <material/MaterialInstanceAsset.hpp>
#include <material/MaterialManager.hpp>
#include <resource/AssetTypes.hpp>
#include <serialization/ProjectSerialization.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// VK-1970: what follows a move of files besides the references in other files.
namespace
{
    namespace fs = std::filesystem;
    using asset::PathMove;

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    void announce(const std::vector<PathMove>& moves)
    {
        events::assetdb::AssetPathsChangedNotification notification;
        notification.moves = moves;
        events::EventDispatcher::instance().publish(notification);
    }

    void filesMoved(const std::vector<PathMove>& moves)
    {
        events::fileops::FilesMovedNotification notification;
        notification.moves = moves;
        events::EventDispatcher::instance().publish(notification);
    }

    void referencesUpdated(const std::vector<PathMove>& moves, const std::vector<std::string>& files)
    {
        events::fileops::ReferencesUpdatedNotification notification;
        notification.moves = moves;
        notification.files = files;
        events::EventDispatcher::instance().publish(notification);
    }

    // The service over an empty database, and what it says about each path.
    struct LoadedAssets
    {
        // Another one each time: the database does not forget which paths it gave.
        const std::string dir = "C:/VK1970/" + std::to_string(++count);
        static inline int count = 0;
        DispatcherScope scope;
        asset::AssetDatabase& database = asset::AssetDatabase::instance();
        services::AssetLifecycleServiceImpl service;
        std::vector<std::string> heard;

        LoadedAssets()
        {
            empty();
            service.registerEventHandlers();
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.subscribe<events::assetdb::AssetPathsChangedNotification>(
                [this](const events::assetdb::AssetPathsChangedNotification& notification)
                {
                    for (const asset::AssetPathChange& change : notification.assets)
                        heard.push_back(change.oldPath + " -> " + change.newPath);
                });
            dispatcher.subscribe<events::lifecycle::AssetReloadedNotification>(
                [this](const events::lifecycle::AssetReloadedNotification& notification)
                {
                    heard.push_back("reload " + notification.path);
                });
            dispatcher.subscribe<events::lifecycle::AssetReleaseReadyNotification>(
                [this](const events::lifecycle::AssetReleaseReadyNotification& notification)
                {
                    heard.push_back("release " + notification.path);
                });
            dispatcher.subscribe<events::resource::AssetSavedNotification>(
                [this](const events::resource::AssetSavedNotification& notification)
                {
                    heard.push_back("rewritten " + notification.filePath);
                });
        }
        ~LoadedAssets() { empty(); }

        void empty() const
        {
            database.clear();
            database.publishPathChanges();
        }
        // As something that is loaded has it: resolved.
        asset::AssetRef load(uint64_t guid, const std::string& path, resource::AssetType type) const
        {
            database.registerAssetWithGUID(asset::AssetGUID::fromValue(guid), path, type);
            const auto ref = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(guid));
            ref.resolve();
            return ref;
        }
        void rename(const asset::AssetRef& ref, const std::string& to) const
        {
            const std::string from = database.getPath(ref.getGUID()).value_or("");
            REQUIRE(database.updatePath(ref.getGUID(), to));
            filesMoved({{from, to}});
        }
        std::vector<std::string> update()
        {
            heard.clear();
            service.update(0.0f);
            return heard;
        }
    };

    std::string refusalOf(const std::vector<std::string>& paths, const std::vector<std::string>& openFiles,
                          bool playing = false)
    {
        return services::moveRefusal(paths, openFiles, playing);
    }
}

TEST_SUITE("AssetMoves")
{
    TEST_CASE("VK-1970: each move is announced once, from update() on the calling thread")
    {
        const DispatcherScope scope;
        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        std::vector<std::string> targets;
        size_t announcements = 0;
        const auto token = events::EventDispatcher::instance().subscribe<events::assetdb::AssetPathsChangedNotification>(
            [&](const events::assetdb::AssetPathsChangedNotification& notification)
            {
                ++announcements;
                for (const PathMove& move : notification.moves)
                    targets.push_back(move.to);
            });

        std::thread worker([]
        {
            for (const char* target : {"C:/game/a", "C:/game/b"})
            {
                events::fileops::FilesMovedNotification notification;
                notification.moves = {{"C:/game/old", target}};
                events::EventDispatcher::instance().publish(notification);
            }
        });
        worker.join();
        CHECK(announcements == 0);

        service.update(0.0f);
        CHECK(announcements == 2);
        CHECK(targets == std::vector<std::string>{"C:/game/a", "C:/game/b"});
        service.update(0.0f);
        CHECK(announcements == 2);
        events::EventDispatcher::instance().unsubscribe(token);
    }

    TEST_CASE("VK-1970: what is loaded has the new path when the move is announced")
    {
        LoadedAssets assets;
        const std::string& dir = assets.dir;
        const auto rock = assets.load(0x1970c1, dir + "/old/rock.vfVFX", resource::AssetType::VFX);
        std::string seen;
        events::EventDispatcher::instance().subscribe<events::assetdb::AssetPathsChangedNotification>(
            [&](const events::assetdb::AssetPathsChangedNotification&) { seen = rock.resolve(); });

        assets.database.updatePath(rock.getGUID(), dir + "/new/rock.vfVFX");
        filesMoved({{dir + "/old", dir + "/new"}});
        CHECK(assets.heard.empty());
        CHECK(assets.update() == std::vector<std::string>{dir + "/old/rock.vfVFX -> " + dir + "/new/rock.vfVFX"});
        CHECK(seen == dir + "/new/rock.vfVFX");
    }

    // The scan of a large project takes seconds. A loaded material names its textures by path and has the old one until
    // its file is rewritten.
    TEST_CASE("VK-1970: what is loaded under the old path goes once the files that name it are rewritten")
    {
        LoadedAssets assets;
        const std::string oldPath = assets.dir + "/old/wood.vfImage";
        const std::string newPath = assets.dir + "/new/wood.vfImage";
        const std::string holder = assets.dir + "/holder.vfVFXSequence";
        const auto wood = assets.load(0x1970c1, oldPath, resource::AssetType::Texture);
        assets.load(0x1970c2, holder, resource::AssetType::VFX);
        const std::vector<PathMove> moves{{assets.dir + "/old", assets.dir + "/new"}};

        assets.database.updatePath(wood.getGUID(), newPath);
        filesMoved(moves);
        CHECK(assets.update() == std::vector<std::string>{oldPath + " -> " + newPath});
        CHECK(assets.update().empty());

        std::string windowsPath = holder;
        std::ranges::replace(windowsPath, '/', '\\');
        referencesUpdated(moves, {windowsPath});
        SUBCASE("nothing took its place")
        {
            CHECK(assets.update() == std::vector<std::string>{"rewritten " + holder, "release " + oldPath});
        }
        SUBCASE("another asset is there now")
        {
            assets.load(0x1970c3, oldPath, resource::AssetType::Texture);
            CHECK(assets.update() == std::vector<std::string>{"rewritten " + holder});
        }
        CHECK(assets.update().empty());
    }

    TEST_CASE("VK-1970: the old paths of two operations go when both scans are over")
    {
        LoadedAssets assets;
        const std::string wood = assets.dir + "/wood.vfImage";
        const std::string rust = assets.dir + "/rust.vfImage";
        const auto first = assets.load(0x1970c1, wood, resource::AssetType::Texture);
        const auto second = assets.load(0x1970c2, rust, resource::AssetType::Texture);
        assets.rename(first, assets.dir + "/oak.vfImage");
        assets.update();
        assets.rename(second, assets.dir + "/iron.vfImage");
        referencesUpdated({}, {});
        CHECK(assets.update() == std::vector<std::string>{rust + " -> " + assets.dir + "/iron.vfImage"});
        referencesUpdated({}, {});
        CHECK(assets.update() == std::vector<std::string>{"release " + wood, "release " + rust});
    }

    TEST_CASE("VK-1970: an asset that a new scan of the project finds elsewhere is followed at once")
    {
        LoadedAssets assets;
        const std::string oldPath = assets.dir + "/a.vfMesh";
        const std::string newPath = assets.dir + "/b.vfMesh";
        const auto rock = assets.load(0x1970c1, oldPath, resource::AssetType::Mesh);
        REQUIRE(assets.database.updatePath(rock.getGUID(), newPath)); // no operation and so no scan of the references
        CHECK(assets.update() == std::vector<std::string>{oldPath + " -> " + newPath, "release " + oldPath});
    }

    // It showed the content of the first one until the editor was restarted.
    TEST_CASE("VK-1970: an asset that takes the name of a loaded one is read again")
    {
        LoadedAssets assets;
        resource::AssetType type = resource::AssetType::Texture;
        std::string expected = "reload ";
        SUBCASE("a texture") {}
        SUBCASE("a mesh") { type = resource::AssetType::Mesh; }
        SUBCASE("a clip") { type = resource::AssetType::Animation; }
        SUBCASE("a sound")
        {
            type = resource::AssetType::Audio;
            expected = "release ";
        }
        SUBCASE("a material")
        {
            type = resource::AssetType::Material;
            expected = "rewritten ";
        }

        const std::string path = assets.dir + "/a";
        const auto first = assets.load(0x1970c1, path, type);
        const auto second = assets.load(0x1970c2, path + "_new", type);
        SUBCASE("the first one was renamed")
        {
            assets.rename(first, path + "_old");
        }
        SUBCASE("the first one was deleted")
        {
            assets.database.unregisterAsset(first.getGUID());
        }
        assets.rename(second, path);
        const auto heard = assets.update();
        CHECK(std::ranges::count(heard, expected + path) == 1);
        CHECK(std::ranges::count(heard, expected + path + "_old") == 0); // nothing can have that
        CHECK(second.resolve() == path);
    }

    TEST_CASE("VK-1970: an asset at a place that nothing had before is not read again")
    {
        LoadedAssets assets;
        const auto rock = assets.load(0x1970c1, assets.dir + "/a.vfMesh", resource::AssetType::Mesh);
        assets.rename(rock, assets.dir + "/b.vfMesh");
        CHECK(assets.update() == std::vector<std::string>{assets.dir + "/a.vfMesh -> " + assets.dir + "/b.vfMesh"});
    }

    // An undo can follow before the next frame. One list of both named a place where nothing is.
    TEST_CASE("VK-1970: operations of one frame are followed one after the other")
    {
        const DispatcherScope scope;
        const fs::path dir = fs::temp_directory_path() / "VertexForge_VK1970_Operations";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        config::ProjectConfig config;
        config.projectName = "Operations";
        config.version = "1.0";
        config.workingDirectory = ".";
        config.startupScene = "scenes/main.vfScene";
        config.inputMapping = "other/keys.vfInputMapping";
        const std::string file = (dir / "game.vfproj").string();
        REQUIRE(serialization::ProjectSerialization::saveProject(config, file));
        services::ProjectServiceImpl project;
        project.registerEventHandlers();
        REQUIRE(project.loadProject(file));
        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        const auto move = [&dir](const char* from, const char* to)
        {
            filesMoved({{(dir / from).string(), (dir / to).string()}});
        };

        move("scenes", "levels");
        move("levels", "scenes"); // the undo
        move("other", "b");
        move("b", "a");
        service.update(0.0f);
        const auto saved = serialization::ProjectSerialization::loadProject(file);
        REQUIRE(saved.has_value());
        CHECK(saved->startupScene == "scenes/main.vfScene");
        CHECK(saved->inputMapping == "a/keys.vfInputMapping");
        fs::remove_all(dir, ec);
    }

    TEST_CASE("VK-1970: a material instance that moved still follows its parent")
    {
        LoadedAssets assets;
        // MaterialManager lives as long as the process, too.
        const fs::path dir =
            fs::temp_directory_path() / ("VertexForge_VK1970_Instance" + std::to_string(LoadedAssets::count));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir / "a");
        fs::create_directories(dir / "b");
        const auto path = [&dir](const char* name) { return (dir / name).generic_string(); };
        auto& manager = material::MaterialManager::instance();
        const auto parent = manager.createMaterial("parent", path("parent.vfMat"));
        REQUIRE(parent != nullptr);
        assets.load(0x1970d1, path("parent.vfMat"), resource::AssetType::Material);
        const auto ref = assets.load(0x1970d2, path("a/inst.vfMatInstance"), resource::AssetType::MaterialInstance);
        const auto instance = manager.createInstance("inst", path("parent.vfMat"), path("a/inst.vfMatInstance"));
        REQUIRE(instance != nullptr);
        REQUIRE(manager.saveInstance(path("a/inst.vfMatInstance"), *instance));

        std::string parentPath = path("parent.vfMat");
        std::string instancePath = path("a/inst.vfMatInstance");
        SUBCASE("the instance moved")
        {
            instancePath = path("b/inst.vfMatInstance");
            fs::rename(path("a/inst.vfMatInstance"), instancePath);
            assets.rename(ref, instancePath);
        }
        SUBCASE("the parent moved")
        {
            parentPath = path("b/parent.vfMat");
            fs::rename(path("parent.vfMat"), parentPath);
            assets.rename(asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0x1970d1)), parentPath);
        }
        assets.update();
        CHECK(manager.getParentOfInstance(instancePath) == parentPath);

        std::vector<std::string> told;
        const auto id = manager.registerChangeCallback([&told](const std::string& changed) { told.push_back(changed); });
        REQUIRE(manager.saveMaterial(parentPath, *parent));
        manager.unregisterChangeCallback(id);
        CHECK(std::ranges::count(told, instancePath) == 1);
        CHECK(assets.database.getAssetCount() == 2); // none at the old place
        fs::remove_all(dir, ec);
    }

    TEST_CASE("VK-1970: a cache that is keyed by a path survives chains and swaps")
    {
        const auto change = [](const char* from, const char* to)
        {
            return asset::AssetPathChange{{}, resource::AssetType::Mesh, from, to, true};
        };
        std::map<std::string, int> cache{{"a", 1}, {"b", 2}, {"c", 3}};
        std::vector<std::string> dropped;
        const auto drop = [&](const std::string& key)
        {
            dropped.push_back(key + std::to_string(cache.at(key)));
            cache.erase(key);
        };
        SUBCASE("a chain")
        {
            asset::renameKeys(cache, std::vector{change("a", "b"), change("b", "d")}, drop);
            CHECK(cache == std::map<std::string, int>{{"b", 1}, {"c", 3}, {"d", 2}});
            CHECK(dropped.empty());
        }
        SUBCASE("a swap")
        {
            asset::renameKeys(cache, std::vector{change("a", "b"), change("b", "a")}, drop);
            CHECK(cache == std::map<std::string, int>{{"a", 2}, {"b", 1}, {"c", 3}});
            CHECK(dropped.empty());
        }
        SUBCASE("a name that is still in use")
        {
            asset::renameKeys(cache, std::vector{change("a", "c"), change("unknown", "b")}, drop);
            CHECK(cache == std::map<std::string, int>{{"b", 2}, {"c", 1}});
            CHECK(dropped == std::vector<std::string>{"c3"});
        }
    }

    // Stop would bring back the paths from before the move.
    TEST_CASE("VK-1970: Play waits until the files have moved and everybody has the new paths")
    {
        const DispatcherScope scope;
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
            [](const events::scene::IsSceneLoadPendingQuery&) { return false; });
        // The next thing that Play asks for. The build fails, so it never starts.
        bool goesOn = false;
        dispatcher.registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
            [&goesOn](const events::scripting::IsScriptsCompiledQuery&)
            {
                goesOn = true;
                return false;
            });
        dispatcher.registerCommandHandler<events::scripting::BuildScriptsCommand>(
            [](const events::scripting::BuildScriptsCommand&)
            {
                services::ScriptBuildResult failed;
                failed.success = false;
                return failed;
            });
        services::EditorModeServiceImpl editor(nullptr);
        editor.registerEventHandlers();
        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        const auto pending = [&] { return dispatcher.query(events::fileops::IsFileOperationPendingQuery{}); };
        const auto startsPlay = [&]
        {
            goesOn = false;
            events::editor::SetEditorModeCommand command;
            command.mode = services::EditorMode::Play;
            dispatcher.execute(command);
            return goesOn;
        };
        CHECK_FALSE(pending());
        REQUIRE(startsPlay());

        dispatcher.publish(events::fileops::FileOpBatchStartedNotification{});
        CHECK(pending());
        CHECK_FALSE(startsPlay());
        filesMoved({{"C:/VK1970/a", "C:/VK1970/b"}});
        dispatcher.publish(events::fileops::FileOpBatchCompletedNotification{});
        CHECK(pending()); // until the stage
        CHECK_FALSE(startsPlay());
        service.update(0.0f);
        CHECK_FALSE(pending());
        CHECK(startsPlay());
    }

    TEST_CASE("VK-1970: the .vfproj names the new place of its files")
    {
        const DispatcherScope scope;
        const fs::path dir = fs::temp_directory_path() / "VertexForge_VK1970_Project";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir / "content");
        const std::string file = (dir / "game.vfproj").string();

        config::ProjectConfig config;
        config.projectName = "Moves";
        config.version = "1.0";
        config.workingDirectory = "content";
        config.startupScene = "scenes/main.vfScene";
        config.fontFallbackChain = {"fonts/a.vfFont", "other/b.vfFont"};
        config.exeIconPath = "scenes/icon.ico";
        config.inputMapping = "scenes/keys.vfInputMapping";
        REQUIRE(serialization::ProjectSerialization::saveProject(config, file));

        services::ProjectServiceImpl project;
        project.registerEventHandlers();
        REQUIRE(project.loadProject(file));

        const std::string content = (dir / "content").string();
        announce({{content + "/unrelated", content + "/else"}});
        CHECK(project.getCurrentProject()->startupScene == "scenes/main.vfScene");

        announce({{content + "/scenes", content + "/levels/all"}, {content + "/fonts", content + "/ui/fonts"}});
        const auto saved = serialization::ProjectSerialization::loadProject(file);
        REQUIRE(saved.has_value());
        for (const config::ProjectConfig& now : {*project.getCurrentProject(), *saved})
        {
            CHECK(now.startupScene == "levels/all/main.vfScene");
            CHECK(now.fontFallbackChain == std::vector<std::string>{"ui/fonts/a.vfFont", "other/b.vfFont"});
            CHECK(now.exeIconPath == "levels/all/icon.ico");
            CHECK(now.inputMapping == "levels/all/keys.vfInputMapping");
        }
        CHECK(saved->workingDirectory == "content");
        fs::remove_all(dir, ec);
    }

    TEST_CASE("VK-1970: the open scene is saved at its new place")
    {
        const DispatcherScope scope;
        services::EditorModeServiceImpl editor(nullptr);
        editor.registerEventHandlers();
        auto& dispatcher = events::EventDispatcher::instance();
        events::scene::SceneSavedNotification saved;
        saved.scenePath = "C:/game/scenes/main.vfScene";
        dispatcher.publish(saved);

        announce({{"C:\\game\\scenes", "C:\\game\\levels"}});
        CHECK(dispatcher.query(events::scene::GetCurrentScenePathQuery{}) == "C:/game/levels/main.vfScene");
    }

    TEST_CASE("VK-1970: files that the open scene keeps in memory cannot move")
    {
        const std::vector<std::string> open{"C:/game/world/main.vfWorld", "C:/game/world/s/0_0.vfSector",
                                            "C:/game/land/hills.vfTerrain"};
        CHECK(refusalOf({"C:/game/rock.vfMesh"}, open).empty());
        CHECK(refusalOf({}, open, true).empty());

        CHECK_FALSE(refusalOf({"C:/game/land/hills.vfTerrain"}, open).empty());
        CHECK_FALSE(refusalOf({"c:\\Game\\Land\\"}, open).empty()); // a folder that holds one
        CHECK_FALSE(refusalOf({"C:/game/rock.vfMesh", "C:/game"}, open).empty());
        CHECK(refusalOf({"C:/game/world/s"}, open).find("0_0.vfSector") != std::string::npos);
        CHECK(refusalOf({"C:/game/lan"}, open).empty());
        CHECK(refusalOf({"C:/game/land/hills.vfTerrainMat"}, open).empty());

        CHECK(refusalOf({"C:/game/rock.vfMesh"}, {}, true).find("Stop Play") != std::string::npos);
    }
}
