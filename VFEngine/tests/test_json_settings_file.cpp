#include <doctest.h>

#include <resource/JsonSettingsFile.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// VK-1938: the plugins' configs and a game's config.json. Whoever loaded the settings, changed one and saved them got {}
// from a file that could not be read, and the save then replaced the user's file with the defaults.

namespace
{
    namespace fs = std::filesystem;

    struct ConfigFolder
    {
        fs::path root = fs::temp_directory_path() / "VertexForge_JsonSettingsFile";
        fs::path config = root / "MyPlugin" / "config.json";
        fs::path copy = root / "MyPlugin" / "config.unreadable.json";
        std::string error;

        ConfigFolder()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
        ~ConfigFolder()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        void put(const std::string& text) const
        {
            fs::create_directories(config.parent_path());
            std::ofstream(config, std::ios::binary) << text;
        }

        static std::string textOf(const fs::path& path)
        {
            std::ifstream file(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(file), {}};
        }
    };
}

TEST_SUITE("JsonSettingsFile")
{
    TEST_CASE("settings file: a saved config loads again, a missing one is empty and no error")
    {
        ConfigFolder folder;
        resource::JsonSettingsFile file;
        CHECK((file.load(folder.config, folder.error) == nlohmann::json::object()));
        CHECK(folder.error.empty());

        REQUIRE(file.save(folder.config, R"({"fog": true})", folder.error)); // creates the folder
        CHECK((resource::JsonSettingsFile{}.load(folder.config, folder.error) == nlohmann::json{{"fog", true}}));
        CHECK(folder.error.empty());
        CHECK_FALSE(fs::exists(folder.copy));
    }

    TEST_CASE("settings file: a file that could not be parsed is copied before the next save replaces it")
    {
        ConfigFolder folder;
        const std::string broken = "{\"fog\": true, \"colour\": }";
        folder.put(broken);
        resource::JsonSettingsFile file;
        CHECK((file.load(folder.config, folder.error) == nlohmann::json::object()));
        CHECK(folder.error.find(folder.config.string()) != std::string::npos);
        CHECK(folder.error.find(folder.copy.string()) != std::string::npos);
        CHECK(folder.textOf(folder.config) == broken); // a load changes nothing
        CHECK_FALSE(fs::exists(folder.copy));

        REQUIRE(file.save(folder.config, R"({"fog": false})", folder.error));
        CHECK(folder.textOf(folder.copy) == broken);
        CHECK((file.load(folder.config, folder.error) == nlohmann::json{{"fog", false}}));
        CHECK(folder.error.empty());

        REQUIRE(file.save(folder.config, R"({"fog": true})", folder.error)); // a good file needs no copy
        CHECK(folder.textOf(folder.copy) == broken);
    }

    TEST_CASE("settings file: an unreadable file that cannot be copied is not replaced")
    {
        ConfigFolder folder;
        folder.put(R"({"fog": true})");
        // Another program holds it without sharing, such as a virus scanner.
        const HANDLE lock = CreateFileW(folder.config.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(lock != INVALID_HANDLE_VALUE);
        resource::JsonSettingsFile file;
        file.load(folder.config, folder.error);
        CHECK_FALSE(folder.error.empty());
        CHECK_FALSE(file.save(folder.config, R"({"fog": false})", folder.error));
        CHECK(folder.error.find(folder.copy.string()) != std::string::npos);
        CloseHandle(lock);
        CHECK(folder.textOf(folder.config) == R"({"fog": true})");

        CHECK(file.save(folder.config, R"({"fog": false})", folder.error));
        CHECK(folder.textOf(folder.copy) == R"({"fog": true})");
        CHECK(folder.textOf(folder.config).find("false") != std::string::npos);
    }

    TEST_CASE("settings file: a second unreadable file does not replace the copy of the first")
    {
        ConfigFolder folder;
        resource::JsonSettingsFile file;
        for (const char* text : {"first", "second", "third"})
        {
            folder.put(text);
            file.load(folder.config, folder.error);
            REQUIRE(file.save(folder.config, "{}", folder.error));
        }
        CHECK(folder.textOf(folder.copy) == "first");
        CHECK(folder.textOf(folder.copy.parent_path() / "config.unreadable.2.json") == "second");
        CHECK(folder.textOf(folder.copy.parent_path() / "config.unreadable.3.json") == "third");

        folder.put("fourth");
        file.load(folder.config, folder.error);
        CHECK(folder.error.find("config.unreadable.4.json") != std::string::npos); // where the next save keeps it
    }

    TEST_CASE("settings file: an unreadable file that the user removed needs no copy")
    {
        ConfigFolder folder;
        folder.put("not json");
        resource::JsonSettingsFile file;
        file.load(folder.config, folder.error);
        fs::remove(folder.config);
        CHECK(file.save(folder.config, R"({"fog": false})", folder.error));
        CHECK_FALSE(fs::exists(folder.copy));
    }
}
