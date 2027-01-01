#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include "print/Log.hpp"
#include "world/WorldDefinition.hpp"
#include "world/WorldDefinitionSerialization.hpp"
#include "world/WorldSectorSerialization.hpp"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

// VK-1959: what a DLL logs reaches the log of the executable. The world serializers live in Serialization.dll.

namespace
{
    namespace fs = std::filesystem;

    struct LogSettings
    {
        const util::LogLevel level = util::minLogLevel.load();
        const bool engineLogs = util::engineLogsEnabled;
        ~LogSettings()
        {
            util::minLogLevel = level;
            util::engineLogsEnabled = engineLogs;
        }
    };

    struct LogFolder
    {
        const fs::path path = fs::temp_directory_path() / "vf_log_host";
        LogFolder()
        {
            fs::remove_all(path);
            fs::create_directories(path);
        }
        ~LogFolder()
        {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
        std::string file(const char* name) const { return (path / name).generic_string(); }
    };

    std::vector<util::LogEntry> linesWith(uint64_t since, std::string_view text)
    {
        std::vector<util::LogEntry> found;
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        for (const util::LogEntry& entry : util::imguiConsoleBuffer)
        {
            if (entry.sequenceNumber >= since && entry.message.find(text) != std::string::npos)
                found.push_back(entry);
        }
        return found;
    }

    std::vector<fs::path> sourceFiles(const fs::path& root)
    {
        std::vector<fs::path> files;
        for (const char* folder : {"VFEngine", "plugins"})
        {
            for (const auto& entry : fs::recursive_directory_iterator(root / folder))
            {
                const std::string extension = entry.path().extension().string();
                if (entry.is_regular_file() && (extension == ".cpp" || extension == ".hpp"))
                    files.push_back(entry.path());
            }
        }
        return files;
    }
}

TEST_CASE("VK-1959: a line logged in a DLL reaches the executable's log once and names its file")
{
    LogFolder folder;
    const uint64_t since = util::logSequenceCounter.load();

    const std::string missing = folder.file("missing.vfWorld");
    world::WorldDefinition definition;
    CHECK_FALSE(world::WorldDefinitionSerialization::load(missing, definition));
    const auto missingLines = linesWith(since, missing);
    REQUIRE(missingLines.size() == 1);
    CHECK(missingLines[0].level == util::LogLevel::Error);

    // A sector file cut off before its section table.
    const std::string sector = folder.file("cut.vfsector");
    REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData({1, 2}, {}, {}, sector));
    fs::resize_file(sector, fs::file_size(sector) - 1);
    const uint64_t beforeSector = util::logSequenceCounter.load();
    std::vector<nlohmann::json> entities;
    CHECK_FALSE(world::WorldSectorSerialization::loadSector(sector, entities));
    const auto sectorLines = linesWith(beforeSector, sector);
    REQUIRE(sectorLines.size() == 1);
    CHECK(sectorLines[0].message.find("it ends before its section table") != std::string::npos);
}

TEST_CASE("VK-1959: a DLL obeys the executable's log level")
{
    LogSettings restored;
    LogFolder folder;
    const std::string file = folder.file("level.vfWorld");
    const world::WorldDefinition definition;

    const auto linesOfASave = [&]
    {
        const uint64_t since = util::logSequenceCounter.load();
        REQUIRE(world::WorldDefinitionSerialization::save(definition, file));
        return linesWith(since, "World saved to: " + file).size();
    };

    util::engineLogsEnabled = true;
    util::minLogLevel = util::LogLevel::Error;
    CHECK(linesOfASave() == 0);
    util::minLogLevel = util::LogLevel::Info;
    CHECK(linesOfASave() == 1);
    util::engineLogsEnabled = false;
    CHECK(linesOfASave() == 0);
}

TEST_CASE("VK-1959: every executable installs the log host before anything logs")
{
    const auto root = repo_scan::findRepoRoot();
    REQUIRE(root.has_value());

    const std::vector<fs::path> mains = {*root / "VFEngine/editor/run/Main.cpp", *root / "VFEngine/runtime/run/Main.cpp",
                                         *root / "VFEngine/tests/main.cpp"};
    for (const fs::path& file : mains)
    {
        CAPTURE(file.generic_string());
        const std::string code = repo_scan::stripComments(repo_scan::readFile(file));
        CHECK(code.find("#include \"print/LogHost.hpp\"") != std::string::npos);
        const std::size_t main = code.find("int main(");
        const std::size_t install = code.find("util::installLogHost();");
        REQUIRE(main != std::string::npos);
        REQUIRE(install != std::string::npos);
        CHECK(install > main);
        for (const char* later : {"installCrashHandler()", "initLogFile(", "context.run()"})
        {
            const std::size_t position = code.find(later, main);
            CHECK((position == std::string::npos || install < position));
        }
    }

    // A second definition of the symbol in one executable does not link, and one in a DLL would never be found.
    for (const fs::path& file : sourceFiles(*root))
    {
        if (std::find(mains.begin(), mains.end(), file) != mains.end() || file.filename() == "test_log_host.cpp")
            continue;
        CAPTURE(file.generic_string());
        CHECK(repo_scan::readFile(file).find("LogHost.hpp\"") == std::string::npos);
    }
}

TEST_CASE("VK-1959: engine code logs through vfLog, never through spdlog itself")
{
    const auto root = repo_scan::findRepoRoot();
    REQUIRE(root.has_value());

    // spdlog's own functions write the log file only, not the Console and logs_read, and ignore the log level.
    static const std::regex direct(R"(spdlog::(trace|debug|info|warn|error|critical)\s*\()");
    for (const fs::path& file : sourceFiles(*root))
    {
        const std::string source = repo_scan::readFile(file);
        if (source.find("spdlog::") == std::string::npos || file.filename() == "test_log_host.cpp")
            continue;
        CAPTURE(file.generic_string());
        CHECK_FALSE(std::regex_search(repo_scan::stripComments(source), direct));
    }
}
