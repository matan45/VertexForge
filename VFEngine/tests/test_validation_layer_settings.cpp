#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include "../graphics/core/ValidationLayerSettings.hpp"

#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// VK-1830: core::Device turns the validation layer's handle wrapping off through VkLayerSettingsCreateInfoEXT (VK-1827),
// but the layer reads unique_handles from the environment first, then from vk_layer_settings.txt, and only then from
// that structure; vkconfig's "Handle Wrapping" defaults to true. When the environment or a settings file may turn the
// wrapping back on, Device now counts it as on, so UpscaleManager keeps Reflex, its latency markers and DLSS Frame
// Generation off. The decision is pure and tested here; Device.cpp needs Vulkan, so its call site is pinned as source
// text. readUniqueHandlesSettings (Graphics, which Tests links) is exercised through this process's environment.

using core::validationsettings::EnvironmentSetting;
using core::validationsettings::SettingsFile;
using core::validationsettings::UniqueHandlesSettings;
using core::validationsettings::firstMissingLayer;
using core::validationsettings::kUniqueHandlesEnvironmentNames;
using core::validationsettings::kUniqueHandlesFileKey;
using core::validationsettings::mayTurnOn;
using core::validationsettings::readUniqueHandlesSettings;
using core::validationsettings::settingValues;
using core::validationsettings::trimmed;
using core::validationsettings::uniqueHandlesTurnedOnBy;

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    UniqueHandlesSettings withEnvironment(const std::string& name, const std::string& value)
    {
        UniqueHandlesSettings settings;
        settings.environment = EnvironmentSetting{name, value};
        return settings;
    }

    UniqueHandlesSettings withFiles(std::vector<SettingsFile> files)
    {
        UniqueHandlesSettings settings;
        settings.files = std::move(files);
        return settings;
    }

    // Sets (nullptr: removes) one of this process's environment variables and restores it when it goes out of scope.
    class ScopedEnvironmentVariable
    {
    public:
        ScopedEnvironmentVariable(const wchar_t* variable, const wchar_t* value) : name{variable}
        {
            const DWORD required = GetEnvironmentVariableW(variable, nullptr, 0);
            if (required != 0)
            {
                std::wstring old(required, L'\0');
                const DWORD written = GetEnvironmentVariableW(variable, old.data(), required);
                if (written < required)
                {
                    old.resize(written);
                    previous = std::move(old);
                }
            }
            SetEnvironmentVariableW(variable, value);
        }

        ~ScopedEnvironmentVariable()
        {
            SetEnvironmentVariableW(name.c_str(), previous ? previous->c_str() : nullptr);
        }

        ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
        ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

    private:
        std::wstring name;
        std::optional<std::wstring> previous;
    };

    // A fresh folder under the temp directory, deleted with everything in it when it goes out of scope.
    class ScopedTempFolder
    {
    public:
        explicit ScopedTempFolder(const std::string& tag)
        {
            std::error_code error;
            path = fs::temp_directory_path(error) / (tag + "-" + std::to_string(GetCurrentProcessId()));
            fs::remove_all(path, error);
            fs::create_directories(path, error);
        }

        ~ScopedTempFolder()
        {
            std::error_code error;
            fs::remove_all(path, error);
        }

        ScopedTempFolder(const ScopedTempFolder&) = delete;
        ScopedTempFolder& operator=(const ScopedTempFolder&) = delete;

        const fs::path& get() const { return path; }

    private:
        fs::path path;
    };

    const SettingsFile* findFile(const UniqueHandlesSettings& settings, const std::string& folderName)
    {
        for (const SettingsFile& file : settings.files)
        {
            if (file.path.find(folderName) != std::string::npos && file.path.ends_with("vk_layer_settings.txt"))
                return &file;
        }
        return nullptr;
    }
}

TEST_SUITE("ValidationLayerSettings")
{
    TEST_CASE("the names are the ones the layer's settings library reads, in its order")
    {
        REQUIRE(kUniqueHandlesEnvironmentNames.size() == 3);
        CHECK(kUniqueHandlesEnvironmentNames[0] == "VK_KHRONOS_VALIDATION_UNIQUE_HANDLES");
        CHECK(kUniqueHandlesEnvironmentNames[1] == "VK_VALIDATION_UNIQUE_HANDLES");
        CHECK(kUniqueHandlesEnvironmentNames[2] == "VK_UNIQUE_HANDLES");
        CHECK(kUniqueHandlesFileKey == "khronos_validation.unique_handles");
    }

    TEST_CASE("only false and 0 turn handle wrapping off; true, 1 and anything else may turn it on")
    {
        CHECK_FALSE(mayTurnOn("false"));
        CHECK_FALSE(mayTurnOn("False"));
        CHECK_FALSE(mayTurnOn(" FALSE\r"));
        CHECK_FALSE(mayTurnOn("0"));
        CHECK_FALSE(mayTurnOn("\t0 "));

        CHECK(mayTurnOn("true"));
        CHECK(mayTurnOn("TRUE"));
        CHECK(mayTurnOn("1"));
        CHECK(mayTurnOn("2"));
        CHECK(mayTurnOn("on"));
        CHECK(mayTurnOn("garbage"));
        CHECK(mayTurnOn("falsey"));

        CHECK(trimmed(" \t value \r\n") == "value");
        CHECK(trimmed(" \r\n").empty());

        const std::optional<std::string> byOne = uniqueHandlesTurnedOnBy(withEnvironment("VK_UNIQUE_HANDLES", "1"));
        REQUIRE(byOne.has_value());
        CHECK(*byOne == "the environment variable VK_UNIQUE_HANDLES=1");
        CHECK(uniqueHandlesTurnedOnBy(withEnvironment("VK_UNIQUE_HANDLES", "garbage")).has_value());
        CHECK_FALSE(uniqueHandlesTurnedOnBy(withEnvironment("VK_UNIQUE_HANDLES", "FALSE")).has_value());
        CHECK_FALSE(uniqueHandlesTurnedOnBy(UniqueHandlesSettings{}).has_value());
    }

    TEST_CASE("the environment wins over the settings files in both directions")
    {
        const SettingsFile fileOn{"C:/on/vk_layer_settings.txt", "khronos_validation.unique_handles = true\n"};
        const SettingsFile fileOff{"C:/off/vk_layer_settings.txt", "khronos_validation.unique_handles = false\n"};

        UniqueHandlesSettings environmentOff = withEnvironment("VK_KHRONOS_VALIDATION_UNIQUE_HANDLES", "false");
        environmentOff.files = {fileOn};
        CHECK_FALSE(uniqueHandlesTurnedOnBy(environmentOff).has_value());

        UniqueHandlesSettings environmentOn = withEnvironment("VK_VALIDATION_UNIQUE_HANDLES", "true");
        environmentOn.files = {fileOff};
        const std::optional<std::string> by = uniqueHandlesTurnedOnBy(environmentOn);
        REQUIRE(by.has_value());
        CHECK(*by == "the environment variable VK_VALIDATION_UNIQUE_HANDLES=true");

        // An empty variable is unset for the layer, so the files decide.
        UniqueHandlesSettings environmentEmpty = withEnvironment("VK_UNIQUE_HANDLES", "");
        environmentEmpty.files = {fileOn};
        const std::optional<std::string> byFile = uniqueHandlesTurnedOnBy(environmentEmpty);
        REQUIRE(byFile.has_value());
        CHECK(*byFile == "khronos_validation.unique_handles = true in C:/on/vk_layer_settings.txt");
    }

    TEST_CASE("settings files are read with CRLF line ends and tabs")
    {
        const std::string text = "khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG\r\n"
                                 "\tkhronos_validation.unique_handles\t=\tTrue\t\r\n"
                                 "khronos_validation.report_flags = error,warn\r\n";
        const std::vector<std::string> values = settingValues(text, kUniqueHandlesFileKey);
        REQUIRE(values.size() == 1);
        CHECK(values[0] == "True");

        // The last line needs no line end.
        const std::vector<std::string> last = settingValues("khronos_validation.unique_handles=0", kUniqueHandlesFileKey);
        REQUIRE(last.size() == 1);
        CHECK(last[0] == "0");

        CHECK(settingValues("", kUniqueHandlesFileKey).empty());
        CHECK(uniqueHandlesTurnedOnBy(withFiles({{"a.txt", text}})).has_value());
    }

    TEST_CASE("comments, other keys, longer keys and empty values are ignored")
    {
        const std::string text = "# khronos_validation.unique_handles = true\r\n"
                                 "khronos_validation.unique_handles_extra = true\n"
                                 "my.khronos_validation.unique_handles = true\n"
                                 "lunarg_api_dump.unique_handles = true\n"
                                 "KHRONOS_VALIDATION.UNIQUE_HANDLES = true\n"
                                 "khronos_validation.unique_handles\n"
                                 "khronos_validation.unique_handles =   \n"
                                 "khronos_validation.unique_handles = # true\n"
                                 "khronos_validation.unique_handles = false # was true\n";
        const std::vector<std::string> values = settingValues(text, kUniqueHandlesFileKey);
        REQUIRE(values.size() == 1);
        CHECK(values[0] == "false");
        CHECK_FALSE(uniqueHandlesTurnedOnBy(withFiles({{"a.txt", text}})).has_value());
    }

    TEST_CASE("a repeated key counts when any of its values may turn wrapping on")
    {
        const std::string text = "khronos_validation.unique_handles = false\n"
                                 "khronos_validation.unique_handles = true\n";
        const std::vector<std::string> values = settingValues(text, kUniqueHandlesFileKey);
        REQUIRE(values.size() == 2);
        CHECK(values[0] == "false");
        CHECK(values[1] == "true");

        const std::optional<std::string> by = uniqueHandlesTurnedOnBy(withFiles({{"C:/x/vk_layer_settings.txt", text}}));
        REQUIRE(by.has_value());
        CHECK(*by == "khronos_validation.unique_handles = true in C:/x/vk_layer_settings.txt");
    }

    TEST_CASE("a later file's true counts after an earlier file's false")
    {
        const std::optional<std::string> by = uniqueHandlesTurnedOnBy(withFiles({
            {"C:/registered/vk_layer_settings.txt", "khronos_validation.unique_handles = false\n"},
            {"C:/work/vk_layer_settings.txt", "khronos_validation.unique_handles = true\n"},
        }));
        REQUIRE(by.has_value());
        CHECK(*by == "khronos_validation.unique_handles = true in C:/work/vk_layer_settings.txt");

        CHECK_FALSE(uniqueHandlesTurnedOnBy(withFiles({
            {"C:/registered/vk_layer_settings.txt", "khronos_validation.unique_handles = false\n"},
            {"C:/work/vk_layer_settings.txt", "khronos_validation.unique_handles = 0\n"},
        })).has_value());
    }

    TEST_CASE("readUniqueHandlesSettings reads this process's environment and VK_LAYER_SETTINGS_PATH")
    {
        const ScopedTempFolder folder("vf-vk1830-layer-settings");
        REQUIRE(fs::is_directory(folder.get()));
        const std::string folderName = folder.get().filename().string();
        const std::string fileText = "khronos_validation.unique_handles = true\r\n";
        {
            std::ofstream out(folder.get() / "vk_layer_settings.txt", std::ios::binary);
            out << fileText;
        }

        const ScopedEnvironmentVariable khronos(L"VK_KHRONOS_VALIDATION_UNIQUE_HANDLES", nullptr);
        const ScopedEnvironmentVariable validation(L"VK_VALIDATION_UNIQUE_HANDLES", nullptr);
        const ScopedEnvironmentVariable plain(L"VK_UNIQUE_HANDLES", nullptr);

        SUBCASE("a folder gets vk_layer_settings.txt appended")
        {
            const ScopedEnvironmentVariable settingsPath(L"VK_LAYER_SETTINGS_PATH", folder.get().c_str());
            const UniqueHandlesSettings settings = readUniqueHandlesSettings();
            CHECK_FALSE(settings.environment.has_value());
            const SettingsFile* file = findFile(settings, folderName);
            REQUIRE(file != nullptr);
            CHECK(file->text == fileText);
            CHECK(uniqueHandlesTurnedOnBy(settings).has_value());
        }

        SUBCASE("a file path is read as it is")
        {
            const fs::path filePath = folder.get() / "vk_layer_settings.txt";
            const ScopedEnvironmentVariable settingsPath(L"VK_LAYER_SETTINGS_PATH", filePath.c_str());
            const UniqueHandlesSettings settings = readUniqueHandlesSettings();
            const SettingsFile* file = findFile(settings, folderName);
            REQUIRE(file != nullptr);
            CHECK(file->text == fileText);
        }

        SUBCASE("the first non-empty variable wins, and it wins over the file")
        {
            const ScopedEnvironmentVariable settingsPath(L"VK_LAYER_SETTINGS_PATH", folder.get().c_str());
            const ScopedEnvironmentVariable off(L"VK_VALIDATION_UNIQUE_HANDLES", L"false");
            const ScopedEnvironmentVariable on(L"VK_UNIQUE_HANDLES", L"true");
            const UniqueHandlesSettings settings = readUniqueHandlesSettings();
            REQUIRE(settings.environment.has_value());
            CHECK(settings.environment->name == "VK_VALIDATION_UNIQUE_HANDLES");
            CHECK(settings.environment->value == "false");
            CHECK(findFile(settings, folderName) != nullptr);
            CHECK_FALSE(uniqueHandlesTurnedOnBy(settings).has_value());
        }
    }

    TEST_CASE("Device::createInstance checks the override after choosing how to turn the wrapping off")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "Device.cpp");

        const std::string check = "if(!validationHandleWrapping){if(conststd::optional<std::string>turnedOnBy="
                                  "validationsettings::uniqueHandlesTurnedOnBy(validationsettings::"
                                  "readUniqueHandlesSettings())){validationHandleWrapping=true;";
        const size_t function = code.find("voidDevice::createInstance()");
        const size_t layersOn = code.find("createInfo.ppEnabledLayerNames=validationLayers.data();");
        const size_t neitherWay = code.find("validationHandleWrapping=true;");
        const size_t overrideCheck = code.find(check);
        const size_t extensionCount =
            code.find("createInfo.enabledExtensionCount=static_cast<uint32_t>(extensions.size());");
        REQUIRE(function != std::string::npos);
        REQUIRE(layersOn != std::string::npos);
        REQUIRE(neitherWay != std::string::npos);
        REQUIRE(overrideCheck != std::string::npos);
        REQUIRE(extensionCount != std::string::npos);

        CHECK(code.find("#include\"ValidationLayerSettings.hpp\"") != std::string::npos);
        CHECK(countOccurrences(code, check) == 1);
        CHECK(countOccurrences(code, "validationHandleWrapping=true;") == 2);
        CHECK(countOccurrences(code, ",*turnedOnBy);") == 1);
        // Inside the debug block: after the layer is enabled and the no-extension branch, before the instance's
        // extensions are set (the instance is created after them).
        CHECK(function < layersOn);
        CHECK(layersOn < neitherWay);
        CHECK(neitherWay < overrideCheck);
        CHECK(overrideCheck < extensionCount);
    }

    TEST_CASE("VK-1940: a wanted layer the machine does not have is named")
    {
        const std::array<const char*, 1> wanted{"VK_LAYER_KHRONOS_validation"};
        CHECK_FALSE(firstMissingLayer(wanted, std::vector<std::string>{"VK_LAYER_NV_optimus", "VK_LAYER_KHRONOS_validation"})
                        .has_value());

        for (const std::vector<std::string>& available :
             {std::vector<std::string>{}, std::vector<std::string>{"VK_LAYER_NV_optimus"},
              std::vector<std::string>{"VK_LAYER_KHRONOS_validation_old"}, std::vector<std::string>{"VK_LAYER_KHRONOS"},
              std::vector<std::string>{"vk_layer_khronos_validation"}})
        {
            const std::optional<std::string_view> missing = firstMissingLayer(wanted, available);
            REQUIRE(missing.has_value());
            CHECK(*missing == "VK_LAYER_KHRONOS_validation");
        }

        const std::array<const char*, 3> several{"a", "b", "c"};
        CHECK(firstMissingLayer(several, std::vector<std::string>{"c", "a"}) == std::optional<std::string_view>("b"));
        CHECK_FALSE(firstMissingLayer({}, std::vector<std::string>{}).has_value());
    }

    TEST_CASE("VK-1940: Device::createInstance names the validation layer only when it is installed")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "Device.cpp");

        const size_t function = code.find("voidDevice::createInstance()");
        REQUIRE(function != std::string::npos);
        const size_t end = code.find("Device::getRequiredExtensions()const", function);
        REQUIRE(end != std::string::npos);
        const std::string body = code.substr(function, end - function);

        const size_t checked = body.find("validationLayerEnabled=debug&&checkValidationLayerSupport();"
                                         "if(validationLayerEnabled){");
        const size_t named = body.find("createInfo.ppEnabledLayerNames=");
        REQUIRE(checked != std::string::npos);
        REQUIRE(named != std::string::npos);
        CHECK(checked < named);
        CHECK(countOccurrences(body, "checkValidationLayerSupport()") == 1);
        CHECK(countOccurrences(body, "createInfo.ppEnabledLayerNames=") == 1);

        // The messenger exists without the layer too, and then nothing validates.
        CHECK(countOccurrences(code, "report.active=validationLayerEnabled&&static_cast<bool>(debugMessenger);") == 1);
    }

    TEST_CASE("readUniqueHandlesSettings reads the registry the way vkconfig writes it")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "graphics" / "core" / "ValidationLayerSettings.cpp");

        CHECK(code.find("#pragmacomment(lib,\"advapi32.lib\")") != std::string::npos);
        CHECK(code.find("RegOpenKeyExW(hive,L\"Software\\\\Khronos\\\\Vulkan\\\\Settings\",0,KEY_READ,&key)")
              != std::string::npos);
        CHECK(code.find("std::vector<wchar_t>name(static_cast<size_t>(longestName)+1);") != std::string::npos);
        CHECK(code.find("if(status==ERROR_NO_MORE_ITEMS){break;}if(status==ERROR_MORE_DATA){continue;}") != std::string::npos);
        CHECK(code.find("if(type==REG_DWORD&&dataSize==sizeof(DWORD)&&data==0)") != std::string::npos);

        const size_t machine = code.find("appendRegisteredFiles(HKEY_LOCAL_MACHINE,candidates);");
        const size_t user = code.find("appendRegisteredFiles(HKEY_CURRENT_USER,candidates);");
        const size_t settingsPath = code.find("environmentPath(\"VK_LAYER_SETTINGS_PATH\")");
        const size_t workingDirectory = code.find("candidates.push_back(workingDirectory/\"vk_layer_settings.txt\");");
        REQUIRE(machine != std::string::npos);
        REQUIRE(user != std::string::npos);
        REQUIRE(settingsPath != std::string::npos);
        REQUIRE(workingDirectory != std::string::npos);
        CHECK(machine < user);
        CHECK(user < settingsPath);
        CHECK(settingsPath < workingDirectory);
    }
}
