#include <doctest.h>

#include <config/EditorPreferencesSerializer.hpp>
#include <impl/editor/EditorSettingsFile.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <share.h>
#include <string>
#include <string_view>
#include <system_error>

// VK-1819 (B6): the user's preferences were lost when the settings file could not be read once: the defaults stayed
// in memory and the next save wrote them over the file. Only a temporary folder here, never the user's own file.

namespace
{
    namespace fs = std::filesystem;
    using services::EditorSettingsFile;
    using services::EditorSettingsLoad;
    using Outcome = EditorSettingsLoad::Outcome;

    constexpr auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;

    struct Folder
    {
        fs::path dir = fs::temp_directory_path() / L"VertexForge_VK1819_Settings_\x05d0\x00e9";

        Folder()
        {
            clear();
            fs::create_directories(dir);
        }
        ~Folder() { clear(); }
        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;

        fs::path settings() const { return dir / "editor_settings.json"; }
        fs::path invalid() const { return dir / "editor_settings.json.invalid"; }

        int files() const
        {
            return static_cast<int>(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}));
        }

    private:
        void clear() const
        {
            std::error_code ec;
            for (const fs::path& path : {settings(), invalid()})
            {
                fs::permissions(path, allWrite, fs::perm_options::add, ec);
            }
            fs::remove_all(dir, ec);
        }
    };

    void put(const fs::path& path, std::string_view text)
    {
        std::ofstream(path, std::ios::binary) << text;
    }

    std::string textOf(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), {}};
    }

    bool mentions(const std::string& text, const fs::path& path)
    {
        return text.find("'" + path.string() + "'") != std::string::npos;
    }

    config::EditorPreferences customSettings()
    {
        auto settings = config::EditorPreferences::createDefault();
        settings.debug.logLevel = "Warning";
        settings.appearance.fontSize = 19;
        settings.audio.globalMuted = true;
        return settings;
    }

    bool same(const config::EditorPreferences& a, const config::EditorPreferences& b)
    {
        return nlohmann::json(a) == nlohmann::json(b);
    }

    bool isDefault(const config::EditorPreferences& settings)
    {
        return same(settings, config::EditorPreferences::createDefault());
    }
}

TEST_SUITE("EditorSettingsFile")
{
    TEST_CASE("VK-1819: a missing file gives the defaults, and saving creates it with its folder")
    {
        const Folder folder;
        const fs::path path = folder.dir / "new" / "editor_settings.json";
        EditorSettingsFile file(path);

        const EditorSettingsLoad missing = file.load();
        CHECK(missing.outcome == Outcome::Missing);
        CHECK(isDefault(missing.settings));
        CHECK(missing.problem.empty());
        CHECK_FALSE(file.savingBlocked());
        CHECK(folder.files() == 0);

        CHECK(file.save(customSettings()) == "");
        const EditorSettingsLoad loaded = EditorSettingsFile(path).load();
        CHECK(loaded.outcome == Outcome::Loaded);
        CHECK(loaded.problem.empty());
        CHECK(same(loaded.settings, customSettings()));
    }

    TEST_CASE("VK-1819: without a home folder nothing is read or written")
    {
        EditorSettingsFile file{fs::path{}};
        const EditorSettingsLoad result = file.load();
        CHECK(result.outcome == Outcome::Missing);
        CHECK(isDefault(result.settings));
        CHECK(file.savingBlocked());
        CHECK(file.save(customSettings()) == "");
    }

    TEST_CASE("VK-1819: an older file without some sections still loads")
    {
        const Folder folder;
        put(folder.settings(), R"({"debug":{"logLevel":"Error"},"future":3})");
        EditorSettingsFile file(folder.settings());

        const EditorSettingsLoad result = file.load();
        CHECK(result.outcome == Outcome::Loaded);
        CHECK(result.settings.debug.logLevel == "Error");
        CHECK(result.settings.appearance.fontSize == config::AppearanceSettings{}.fontSize);
        CHECK(folder.files() == 1);
    }

    TEST_CASE("VK-1819: a file that cannot be opened is never written in this session")
    {
        const Folder folder;
        REQUIRE(EditorSettingsFile(folder.settings()).save(customSettings()) == "");
        const std::string before = textOf(folder.settings());
        EditorSettingsFile file(folder.settings());

        // Another program holds the file without sharing it.
        std::FILE* holder = _wfsopen(folder.settings().c_str(), L"rb", _SH_DENYRW);
        REQUIRE(holder != nullptr);
        const EditorSettingsLoad result = file.load();
        std::fclose(holder);

        CHECK(result.outcome == Outcome::Unreadable);
        CHECK(isDefault(result.settings));
        CHECK(mentions(result.problem, folder.settings()));
        CHECK(file.savingBlocked());

        // Free again, but what is in memory did not come from it.
        CHECK(file.save(result.settings) == "");
        CHECK(textOf(folder.settings()) == before);
        CHECK(folder.files() == 1);

        // The next start reads it.
        CHECK(same(EditorSettingsFile(folder.settings()).load().settings, customSettings()));
    }

    TEST_CASE("VK-1819: the bytes of an invalid file are kept beside it before a save may replace them")
    {
        const char* text = "";
        SUBCASE("cut in the middle") { text = "{\r\n  \"debug\": {\"logLevel\": \"Warn"; }
        SUBCASE("empty") { text = ""; }
        SUBCASE("null") { text = "null"; }
        SUBCASE("not an object") { text = "[1, 2]"; }
        SUBCASE("a value of a wrong type") { text = R"({"debug":{"showFPS":false},"appearance":{"fontSize":"big"}})"; }
        SUBCASE("a section of a wrong type") { text = R"({"appearance":{"fontSize":19},"debug":"Error"})"; }

        const Folder folder;
        put(folder.settings(), text);
        put(folder.invalid(), "an older copy, longer than the new one: 0123456789 0123456789 0123456789");
        EditorSettingsFile file(folder.settings());
        REQUIRE(file.invalidCopy() == folder.invalid());

        const EditorSettingsLoad result = file.load();
        CHECK(result.outcome == Outcome::Invalid);
        CHECK(isDefault(result.settings));
        CHECK(mentions(result.problem, folder.settings()));
        CHECK(mentions(result.problem, folder.invalid()));
        CHECK(textOf(folder.invalid()) == text);
        CHECK(textOf(folder.settings()) == text);

        CHECK_FALSE(file.savingBlocked());
        CHECK(file.save(customSettings()) == "");
        CHECK(same(EditorSettingsFile(folder.settings()).load().settings, customSettings()));
        CHECK(textOf(folder.invalid()) == text);
        CHECK(folder.files() == 2);
    }

    TEST_CASE("VK-1819: an invalid file that cannot be copied is left as it is")
    {
        const Folder folder;
        put(folder.settings(), "{ my settings");
        put(folder.invalid(), "older");
        fs::permissions(folder.invalid(), allWrite, fs::perm_options::remove);
        EditorSettingsFile file(folder.settings());

        const EditorSettingsLoad result = file.load();
        CHECK(result.outcome == Outcome::Invalid);
        CHECK(isDefault(result.settings));
        CHECK(result.problem.find("could not be copied") != std::string::npos);
        CHECK(file.savingBlocked());

        CHECK(file.save(customSettings()) == "");
        CHECK(textOf(folder.settings()) == "{ my settings");
        CHECK(textOf(folder.invalid()) == "older");
        CHECK(folder.files() == 2);
    }

    TEST_CASE("VK-1819: a save that fails says so and leaves the previous file whole")
    {
        const Folder folder;
        EditorSettingsFile file(folder.settings());
        REQUIRE(file.save(customSettings()) == "");
        const std::string before = textOf(folder.settings());

        SUBCASE("read-only")
        {
            fs::permissions(folder.settings(), allWrite, fs::perm_options::remove);
            CHECK(mentions(file.save(config::EditorPreferences::createDefault()), folder.settings()));
        }
        SUBCASE("a string that is not UTF-8")
        {
            auto settings = config::EditorPreferences::createDefault();
            settings.exportSettings.lastOutputDirectory = "C:/\xff\xfe";
            CHECK(mentions(file.save(settings), folder.settings()));
        }

        CHECK(textOf(folder.settings()) == before);
        CHECK(folder.files() == 1);
        CHECK_FALSE(file.savingBlocked());
    }
}
