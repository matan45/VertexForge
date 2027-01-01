#include <doctest.h>

#include "events/EventDispatcher.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/save/ConfigEvents.hpp"
#include "events/save/SaveEvents.hpp"
#include "impl/save/ConfigService.hpp"
#include "impl/save/SaveService.hpp"
#include "test_repo_scan_helpers.hpp"

// Editor code that no library holds.
#include "windows/contentbrowser/BookmarkManager.cpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// ============================================================
// VK-1684: SaveService and ConfigService keep their files in a state folder under the .vfproj's folder
// (the editor: .vertexforge, hidden from the content browser and never exported). GetProjectPathQuery
// answers the .vfproj FILE path; both services used to append to it ("Game.vfproj/saves"), so nothing
// could be written. VK-1726: an absolute state folder (the Runtime's per-user or portable folder) is
// used as it is. The folders have Hebrew names, so the narrow paths run through the UTF-8 code page too.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    // "שמירה" (saving), as UTF-16 and as UTF-8.
    const std::wstring kHebrewWide = L"שמירה";
    const std::string kHebrewUtf8 = "\xD7\xA9\xD7\x9E\xD7\x99\xD7\xA8\xD7\x94";

    struct DispatcherScope
    {
        DispatcherScope()
        {
            events::EventDispatcher::instance().clear();
        }

        ~DispatcherScope()
        {
            events::EventDispatcher::instance().clear();
        }
    };

    // A project folder in the temp directory, answered by GetProjectPathQuery as <folder>/Game.vfproj.
    // Declare it after a DispatcherScope, which removes the handler again.
    struct TempProjectFolder
    {
        fs::path folder;
        fs::path projectFile;

        explicit TempProjectFolder(std::wstring_view name)
        {
            folder = fs::temp_directory_path() / (L"VertexForge_SavePaths_" + std::wstring(name) + L"_" + kHebrewWide);
            std::error_code ec;
            fs::remove_all(folder, ec);
            fs::create_directories(folder);
            projectFile = folder / L"Game.vfproj";

            events::EventDispatcher::instance().registerQueryHandler<events::project::GetProjectPathQuery>(
                [file = projectFile](const events::project::GetProjectPathQuery&) -> std::optional<std::string>
                {
                    return file.string();
                });
        }

        ~TempProjectFolder()
        {
            std::error_code ec;
            fs::remove_all(folder, ec);
        }
    };

    std::string textOf(const fs::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    }

    // Two project folders; GetProjectPathQuery answers `open`, which a case changes as the editor would.
    struct TwoProjects
    {
        DispatcherScope dispatcherScope;
        fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_TwoProjects_" + kHebrewWide);
        std::optional<std::string> open;

        TwoProjects()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            events::EventDispatcher::instance().registerQueryHandler<events::project::GetProjectPathQuery>(
                [this](const events::project::GetProjectPathQuery&) { return open; });
        }

        ~TwoProjects()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        std::string project(const char* name) const { return (root / name / "Game.vfproj").string(); }
        fs::path configOf(const char* name) const { return root / name / ".vertexforge" / "config.json"; }

        void writeConfig(const char* name, const char* text) const
        {
            fs::create_directories(configOf(name).parent_path());
            std::ofstream(configOf(name)) << text;
        }

        nlohmann::json savedConfig(const char* name) const { return nlohmann::json::parse(textOf(configOf(name))); }
    };
}

TEST_SUITE("SavePaths")
{
    TEST_CASE("the editor's save slots live in the project's .vertexforge folder")
    {
        DispatcherScope dispatcherScope;
        TempProjectFolder project(L"EditorSlots");

        services::SaveService saves(nullptr, nullptr, fs::path(L".vertexforge"));
        REQUIRE(saves.createSlot("slot1"));

        CHECK(fs::is_directory(project.folder / L".vertexforge" / L"saves" / L"slot1"));
        CHECK_FALSE(fs::exists(project.folder / L"saves"));
        CHECK(saves.listSlots() == std::vector<std::string>{"slot1"});

        REQUIRE(saves.deleteSlot("slot1"));
        CHECK_FALSE(fs::exists(project.folder / L".vertexforge" / L"saves" / L"slot1"));
        CHECK(saves.listSlots().empty());
    }

    TEST_CASE("an absolute state folder holds the save slots, with or without a project")
    {
        // VK-1726: the Runtime passes its per-user %LOCALAPPDATA%\<Publisher>\<Game> (or, for a portable
        // build, the game's own folder) and never depends on GetProjectPathQuery.
        DispatcherScope dispatcherScope;
        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_GameState_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);

        {
            // No GetProjectPathQuery handler at all (it would throw if asked).
            services::SaveService saves(nullptr, nullptr, root);
            REQUIRE(saves.createSlot("slot1"));
            CHECK(fs::is_directory(root / L"saves" / L"slot1", ec));
            CHECK(saves.listSlots() == std::vector<std::string>{"slot1"});
        }

        {
            // A project is open: the slots still go in the state folder, nothing beside the .vfproj.
            TempProjectFolder project(L"GameStateSlots");
            services::SaveService saves(nullptr, nullptr, root);
            REQUIRE(saves.createSlot("slot2"));
            CHECK(fs::is_directory(root / L"saves" / L"slot2", ec));
            CHECK_FALSE(fs::exists(project.folder / L"saves", ec));
            REQUIRE(saves.deleteSlot("slot1"));
            CHECK(saves.listSlots() == std::vector<std::string>{"slot2"});
        }

        fs::remove_all(root, ec);
    }

    TEST_CASE("without a project the save slots live in the folder the editor gave")
    {
        // VK-1732: an installed editor passes ~/.vertexforge/editor/saves, so a slot made with no project open
        // never lands in the install folder (its working directory).
        DispatcherScope dispatcherScope;
        events::EventDispatcher::instance().registerQueryHandler<events::project::GetProjectPathQuery>(
            [](const events::project::GetProjectPathQuery&) -> std::optional<std::string> { return std::nullopt; });

        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_NoProject_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path folder = root / L"saves";

        services::SaveService saves(nullptr, nullptr, fs::path(L".vertexforge"), folder);
        REQUIRE(saves.createSlot("slot1"));
        CHECK(fs::is_directory(folder / L"slot1"));
        CHECK(saves.listSlots() == std::vector<std::string>{"slot1"});
        REQUIRE(saves.deleteSlot("slot1"));
        CHECK_FALSE(fs::exists(folder / L"slot1"));

        fs::remove_all(root, ec);
    }

    TEST_CASE("the editor's config.json lives in the project's .vertexforge folder")
    {
        DispatcherScope dispatcherScope;
        TempProjectFolder project(L"EditorConfig");

        {
            services::ConfigService config{fs::path(L".vertexforge")};
            config.setInt("answer", 42);
        }

        CHECK(fs::is_regular_file(project.folder / L".vertexforge" / L"config.json"));
        CHECK_FALSE(fs::exists(project.folder / L"config.json"));

        services::ConfigService reloaded{fs::path(L".vertexforge")};
        CHECK(reloaded.getInt("answer", 0) == 42);
    }

    TEST_CASE("an absolute state folder holds config.json, with or without a project")
    {
        DispatcherScope dispatcherScope;
        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_GameConfig_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);

        {
            // No GetProjectPathQuery handler: the folder is created on the first write.
            services::ConfigService config{root};
            config.setString("player", kHebrewUtf8);
        }
        CHECK(fs::is_regular_file(root / L"config.json", ec));

        {
            TempProjectFolder project(L"GameStateConfig");
            services::ConfigService reloaded{root};
            CHECK(reloaded.getString("player", "") == kHebrewUtf8);
            reloaded.setInt("answer", 42);
            CHECK_FALSE(fs::exists(project.folder / L"config.json", ec));
        }

        services::ConfigService again{root};
        CHECK(again.getInt("answer", 0) == 42);

        fs::remove_all(root, ec);
    }

    TEST_CASE("VK-1938: a config that cannot be written leaves the old config.json whole")
    {
        DispatcherScope dispatcherScope;
        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_Atomic_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path file = root / L"config.json";

        services::ConfigService config{root};
        config.setInt("answer", 41);
        config.finishWrites();
        fs::create_hard_link(file, root / L"old.json"); // a second name shows what a save does to the old file
        config.setInt("answer", 42);
        config.finishWrites();
        CHECK(services::ConfigService{root}.getInt("answer", 0) == 42);
        fs::remove(file);
        fs::rename(root / L"old.json", file);
        CHECK(services::ConfigService{root}.getInt("answer", 0) == 41);

        fs::permissions(file, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                        fs::perm_options::remove);
        config.setInt("answer", 43); // logs an error
        config.finishWrites();
        CHECK(services::ConfigService{root}.getInt("answer", 0) == 41);
        fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
        fs::remove_all(root, ec);
    }

    TEST_CASE("VK-1938: a config.json that cannot be read is kept before a set replaces it")
    {
        DispatcherScope dispatcherScope;
        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_Unreadable_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path file = root / L"config.json";
        const fs::path copy = root / L"config.unreadable.json";
        const std::string broken = "{\"volume\": 0.5, \"answer\": }";
        fs::create_directories(root);
        std::ofstream(file, std::ios::binary) << broken;
        services::ConfigService config{root};
        CHECK(config.getInt("answer", 7) == 7);
        // Another program holds the file without sharing, so it cannot be copied.
        const HANDLE lock = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(lock != INVALID_HANDLE_VALUE);
        config.setInt("answer", 41); // logs an error
        config.finishWrites();
        CloseHandle(lock);
        CHECK(textOf(file) == broken);
        CHECK_FALSE(fs::exists(copy));
        CHECK(config.getInt("answer", 7) == 41); // still valid for this session

        config.setInt("answer", 42);
        config.finishWrites();
        CHECK(textOf(copy) == broken);
        CHECK(services::ConfigService{root}.getInt("answer", 0) == 42);

        config.setInt("answer", 43); // the file is good now
        config.finishWrites();
        CHECK(textOf(copy) == broken);
        fs::remove_all(root, ec);
    }

    TEST_CASE("VK-1971: the config of a project that opens after the first use is read")
    {
        // The editor asks for the bookmarks before its startup project is open.
        TwoProjects projects;
        projects.writeConfig("A", R"({"answer": 7, "name": "a"})");
        services::ConfigService config{fs::path(L".vertexforge")};
        CHECK(config.getInt("answer", 1) == 1);
        config.setInt("noProject", 3);

        projects.open = projects.project("A");
        CHECK(config.getInt("answer", 1) == 7);
        config.setInt("answer", 8);
        config.finishWrites();
        CHECK(projects.savedConfig("A") == nlohmann::json{{"answer", 8}, {"name", "a"}});
    }

    TEST_CASE("VK-1971: every project keeps its own config")
    {
        TwoProjects projects;
        projects.writeConfig("A", R"({"a": 1})");
        projects.writeConfig("B", R"({"b": 2})");
        services::ConfigService config{fs::path(L".vertexforge")};

        projects.open = projects.project("A");
        config.setInt("a", 10);
        config.setInt("a", 11); // still waits for its write when the project changes
        projects.open = projects.project("B");
        CHECK(config.getInt("a", 0) == 0);
        CHECK(projects.savedConfig("A") == nlohmann::json{{"a", 11}});
        config.setInt("b", 20);

        projects.open.reset();
        CHECK(config.getInt("b", 0) == 0);
        CHECK(projects.savedConfig("B") == nlohmann::json{{"b", 20}});

        projects.open = projects.project("A");
        CHECK(config.getInt("a", 0) == 11);
    }

    TEST_CASE("VK-1971: a value that is there already is not written again")
    {
        TwoProjects projects;
        projects.open = projects.project("A");
        services::ConfigService config{fs::path(L".vertexforge")};
        config.setInt("whole", 1);
        config.setString("name", "a");
        config.finishWrites();

        std::ofstream(projects.configOf("A")) << "{}"; // shows whether a set writes
        config.setInt("whole", 1);
        config.setString("name", "a");
        config.finishWrites();
        CHECK(textOf(projects.configOf("A")) == "{}");

        config.setFloat("whole", 1.0); // equal as JSON, but getInt would not find it any more
        config.finishWrites();
        CHECK(projects.savedConfig("A")["whole"].is_number_float());
        CHECK(config.getFloat("whole", 0.0) == 1.0);
    }

    TEST_CASE("VK-1971: many sets, from several threads, end with every last value in the file")
    {
        TwoProjects projects;
        projects.open = projects.project("A");
        {
            services::ConfigService config{fs::path(L".vertexforge")};
            std::vector<std::thread> threads;
            for (int thread = 0; thread < 4; ++thread)
            {
                threads.emplace_back([&config, thread]
                {
                    for (int value = 0; value <= 1000; ++value)
                        config.setInt("thread" + std::to_string(thread), value);
                });
            }
            for (std::thread& thread : threads)
                thread.join();
            CHECK(config.getInt("thread0", 0) == 1000);
        }
        CHECK(projects.savedConfig("A") ==
              nlohmann::json{{"thread0", 1000}, {"thread1", 1000}, {"thread2", 1000}, {"thread3", 1000}});
    }

    TEST_CASE("VK-1971: a write that failed is tried again by the next set, also of the same value")
    {
        TwoProjects projects;
        projects.writeConfig("A", R"({"answer": 1})");
        projects.open = projects.project("A");
        const fs::path file = projects.configOf("A");
        services::ConfigService config{fs::path(L".vertexforge")};

        fs::permissions(file, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                        fs::perm_options::remove);
        config.setInt("answer", 2);
        config.finishWrites();
        fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
        CHECK(projects.savedConfig("A") == nlohmann::json{{"answer", 1}});

        config.setInt("answer", 2);
        config.finishWrites();
        CHECK(projects.savedConfig("A") == nlohmann::json{{"answer", 2}});
    }

    TEST_CASE("VK-1971: the loaded values stay when nobody answers for the project any more")
    {
        TwoProjects projects;
        projects.writeConfig("A", R"({"answer": 7})");
        projects.open = projects.project("A");
        services::ConfigService config{fs::path(L".vertexforge")};
        REQUIRE(config.getInt("answer", 1) == 7);

        events::EventDispatcher::instance().clear(); // as while the editor closes
        CHECK(config.getInt("answer", 1) == 7);
        config.setInt("answer", 8);
        config.finishWrites();
        CHECK(projects.savedConfig("A") == nlohmann::json{{"answer", 8}});
    }

    TEST_CASE("VK-1971: the bookmarks are those of the open project")
    {
        TwoProjects projects;
        services::ConfigService config{fs::path(L".vertexforge")};
        config.registerEventHandlers(events::EventDispatcher::instance());
        windows::BookmarkManager bookmarks; // no project is open yet

        projects.open = projects.project("A");
        bookmarks.load();
        bookmarks.addBookmark("Assets/Trees");
        projects.open = projects.project("B");
        bookmarks.load();
        CHECK(bookmarks.getBookmarks().empty());
        bookmarks.addBookmark("Assets/Cars");

        projects.open = projects.project("A");
        bookmarks.load();
        REQUIRE(bookmarks.getBookmarks().size() == 1);
        CHECK(bookmarks.getBookmarks()[0].path == "Assets/Trees");

        config.setString("contentBrowser.bookmarks", "[1"); // damaged by hand
        bookmarks.load();
        CHECK(bookmarks.getBookmarks().empty());

        const auto repo = repo_scan::findRepoRoot();
        REQUIRE(repo.has_value());
        const std::string browser =
            repo_scan::readFile(*repo / "VFEngine/editor/windows/contentbrowser/ContentBrowser.cpp");
        const std::size_t loaded = browser.find("subscribe<events::project::ProjectLoadedNotification>");
        REQUIRE(loaded != std::string::npos);
        const std::size_t reload = browser.find("bookmarkManager->load();", loaded);
        REQUIRE(reload != std::string::npos);
        CHECK(reload < browser.find("dispatcher.subscribe<", loaded + 1));
    }

    TEST_CASE("a service unregisters its handlers on destruction, only when it registered them")
    {
        // VK-1726: the handlers capture `this`; the dispatcher keys them by type, so an instance that never
        // registered must leave the registered one's in place.
        DispatcherScope dispatcherScope;
        auto& dispatcher = events::EventDispatcher::instance();
        const fs::path root = fs::temp_directory_path() / (L"VertexForge_SavePaths_Unregister_" + kHebrewWide);
        std::error_code ec;
        fs::remove_all(root, ec);

        events::save::GetConfigIntQuery configQuery;
        configQuery.key = "missing";
        configQuery.defaultValue = 7;
        {
            services::ConfigService registered{root};
            registered.registerEventHandlers(dispatcher);
            {
                services::ConfigService bystander{root};
            }
            CHECK(dispatcher.query(configQuery) == 7);
        }
        CHECK_THROWS(dispatcher.query(configQuery));

        {
            services::SaveService registered(nullptr, nullptr, root);
            registered.registerEventHandlers(dispatcher);
            {
                services::SaveService bystander(nullptr, nullptr, root);
            }
            CHECK(dispatcher.query(events::save::ListSaveSlotsQuery{}).empty());
        }
        CHECK_THROWS(dispatcher.query(events::save::ListSaveSlotsQuery{}));

        fs::remove_all(root, ec);
    }
}
