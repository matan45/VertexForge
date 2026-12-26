#include "ValidationLayerSettings.hpp"

#include <climits>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#pragma comment(lib, "advapi32.lib")
#endif

namespace core::validationsettings
{
    namespace
    {
        namespace fs = std::filesystem;

#ifdef _WIN32
        // Invalid UTF-16 becomes U+FFFD; an empty string when the conversion fails.
        std::string toUtf8(const std::wstring& wide)
        {
            if (wide.empty() || wide.size() > static_cast<size_t>(INT_MAX))
            {
                return {};
            }
            const int length = static_cast<int>(wide.size());
            const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
            if (size <= 0)
            {
                return {};
            }
            std::string utf8(static_cast<size_t>(size), '\0');
            if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, utf8.data(), size, nullptr, nullptr) != size)
            {
                return {};
            }
            return utf8;
        }

        // The variable's value, or nullopt when it is missing or empty (the layer treats an empty one as unset).
        std::optional<std::wstring> environmentWide(std::string_view asciiName)
        {
            const std::wstring name(asciiName.begin(), asciiName.end());
            const DWORD required = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
            if (required == 0)
            {
                return std::nullopt;
            }
            std::wstring value(required, L'\0');
            const DWORD written = GetEnvironmentVariableW(name.c_str(), value.data(), required);
            if (written == 0 || written >= required)
            {
                return std::nullopt; // empty, or changed between the two calls
            }
            value.resize(written);
            return value;
        }

        // The settings files vkconfig registers under one hive: REG_DWORD values of 0 whose names are the file paths.
        void appendRegisteredFiles(HKEY hive, std::vector<fs::path>& paths)
        {
            HKEY key = nullptr;
            if (RegOpenKeyExW(hive, L"Software\\Khronos\\Vulkan\\Settings", 0, KEY_READ, &key) != ERROR_SUCCESS)
            {
                return;
            }

            DWORD longestName = 0; // in characters, without the terminator
            if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &longestName,
                                 nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            {
                std::vector<wchar_t> name(static_cast<size_t>(longestName) + 1);
                for (DWORD index = 0;; ++index)
                {
                    DWORD nameLength = static_cast<DWORD>(name.size());
                    DWORD type = 0;
                    DWORD data = 0;
                    DWORD dataSize = sizeof(data);
                    const LSTATUS status = RegEnumValueW(key, index, name.data(), &nameLength, nullptr, &type,
                                                         reinterpret_cast<LPBYTE>(&data), &dataSize);
                    if (status == ERROR_NO_MORE_ITEMS)
                    {
                        break;
                    }
                    if (status == ERROR_MORE_DATA)
                    {
                        continue; // a name added since the size query, or data larger than a DWORD: not a DWORD 0
                    }
                    if (status != ERROR_SUCCESS)
                    {
                        break;
                    }
                    if (type == REG_DWORD && dataSize == sizeof(DWORD) && data == 0)
                    {
                        paths.emplace_back(std::wstring(name.data(), nameLength));
                    }
                }
            }
            RegCloseKey(key);
        }
#endif

        std::optional<std::string> environmentText(std::string_view name)
        {
#ifdef _WIN32
            if (std::optional<std::wstring> value = environmentWide(name))
            {
                return toUtf8(*value);
            }
            return std::nullopt;
#else
            const char* value = std::getenv(std::string(name).c_str());
            if (value == nullptr || *value == '\0')
            {
                return std::nullopt;
            }
            return std::string(value);
#endif
        }

        std::optional<fs::path> environmentPath(std::string_view name)
        {
#ifdef _WIN32
            if (std::optional<std::wstring> value = environmentWide(name))
            {
                return fs::path(*value);
            }
            return std::nullopt;
#else
            if (std::optional<std::string> value = environmentText(name))
            {
                return fs::path(*value);
            }
            return std::nullopt;
#endif
        }

        std::string pathText(const fs::path& path)
        {
#ifdef _WIN32
            return toUtf8(path.native());
#else
            return path.native();
#endif
        }

        // The file's text, or nullopt when it is not a readable regular file.
        std::optional<std::string> readText(const fs::path& path)
        {
            std::error_code error;
            if (!fs::is_regular_file(path, error))
            {
                return std::nullopt;
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return text;
        }
    }

    UniqueHandlesSettings readUniqueHandlesSettings()
    {
        UniqueHandlesSettings settings;
        try
        {
            for (const std::string_view name : kUniqueHandlesEnvironmentNames)
            {
                if (std::optional<std::string> value = environmentText(name))
                {
                    settings.environment = EnvironmentSetting{std::string(name), std::move(*value)};
                    break;
                }
            }

            std::vector<fs::path> candidates;
#ifdef _WIN32
            appendRegisteredFiles(HKEY_LOCAL_MACHINE, candidates);
            appendRegisteredFiles(HKEY_CURRENT_USER, candidates);
#endif
            if (std::optional<fs::path> settingsPath = environmentPath("VK_LAYER_SETTINGS_PATH"))
            {
                std::error_code error;
                if (fs::is_directory(*settingsPath, error))
                {
                    *settingsPath /= "vk_layer_settings.txt";
                }
                candidates.push_back(std::move(*settingsPath));
            }
            std::error_code error;
            const fs::path workingDirectory = fs::current_path(error);
            if (!error)
            {
                candidates.push_back(workingDirectory / "vk_layer_settings.txt");
            }

            for (const fs::path& candidate : candidates)
            {
                if (std::optional<std::string> text = readText(candidate))
                {
                    settings.files.push_back(SettingsFile{pathText(candidate), std::move(*text)});
                }
            }
        }
        catch (const std::exception&)
        {
            // Only an allocation can throw here; what was collected so far is returned.
        }
        return settings;
    }
}
