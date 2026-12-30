#pragma once

// VK-1830: core::Device asks the Vulkan validation layer to stop wrapping handles (VK-1827) through the
// VkLayerSettingsCreateInfoEXT it chains. The layer's settings library reads every setting from the environment first,
// then from vk_layer_settings.txt, and only then from that structure (Vulkan-Utility-Libraries
// vkuGetLayerSettingValues), and vkconfig's "Handle Wrapping" defaults to true. This header holds the pure part of
// the check (Tests includes it); readUniqueHandlesSettings, which reads the environment, the registry and the files,
// lives in ValidationLayerSettings.cpp.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace core::validationsettings
{
    // The first wanted layer the machine does not have, or nullopt (VK-1940). Names are compared exactly, as the
    // Vulkan loader does.
    inline std::optional<std::string_view> firstMissingLayer(std::span<const char* const> wanted,
                                                             std::span<const std::string> available)
    {
        for (const std::string_view name : wanted)
        {
            if (std::ranges::find(available, name) == available.end())
            {
                return name;
            }
        }
        return std::nullopt;
    }

    // The environment variables the settings library reads for unique_handles, in the order it tries them
    // (full layer key, vendor trimmed, namespace trimmed); the first non-empty one wins.
    inline constexpr std::array<std::string_view, 3> kUniqueHandlesEnvironmentNames{
        "VK_KHRONOS_VALIDATION_UNIQUE_HANDLES", "VK_VALIDATION_UNIQUE_HANDLES", "VK_UNIQUE_HANDLES"};

    // The key of unique_handles in vk_layer_settings.txt.
    inline constexpr std::string_view kUniqueHandlesFileKey = "khronos_validation.unique_handles";

    struct EnvironmentSetting
    {
        std::string name;  // one of kUniqueHandlesEnvironmentNames
        std::string value; // UTF-8
    };

    struct SettingsFile
    {
        std::string path; // UTF-8, for the log
        std::string text;
    };

    struct UniqueHandlesSettings
    {
        std::optional<EnvironmentSetting> environment; // the first non-empty kUniqueHandlesEnvironmentNames entry
        std::vector<SettingsFile> files;                // every vk_layer_settings.txt the layer may read
    };

    // ASCII whitespace trimmed from both ends (a CRLF file leaves '\r' at each line's end).
    inline std::string_view trimmed(std::string_view text)
    {
        constexpr std::string_view whitespace = " \t\r\n\f\v";
        const size_t first = text.find_first_not_of(whitespace);
        if (first == std::string_view::npos)
        {
            return {};
        }
        const size_t last = text.find_last_not_of(whitespace);
        return text.substr(first, last - first + 1);
    }

    inline bool equalsIgnoringAsciiCase(std::string_view left, std::string_view right)
    {
        if (left.size() != right.size())
        {
            return false;
        }
        for (size_t i = 0; i < left.size(); ++i)
        {
            char a = left[i];
            char b = right[i];
            if (a >= 'A' && a <= 'Z')
            {
                a = static_cast<char>(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z')
            {
                b = static_cast<char>(b - 'A' + 'a');
            }
            if (a != b)
            {
                return false;
            }
        }
        return true;
    }

    // Whether a unique_handles value may turn handle wrapping on. Layer versions parse booleans differently, so only
    // the spellings every version reads as off count as off: "false" (any case) and "0", trimmed.
    inline bool mayTurnOn(std::string_view value)
    {
        const std::string_view text = trimmed(value);
        return !(equalsIgnoringAsciiCase(text, "false") || text == "0");
    }

    // Every non-empty value `key` has in a vk_layer_settings.txt text, in file order. Lines are "key = value"; a '#'
    // starts a comment anywhere on a line; keys and values are trimmed; LF and CRLF both end a line. An empty value is
    // skipped: the layer then falls back to the application's setting. The layer keeps the last occurrence of a key;
    // every occurrence is returned so the caller can be cautious.
    inline std::vector<std::string> settingValues(std::string_view fileText, std::string_view key)
    {
        std::vector<std::string> values;
        size_t lineStart = 0;
        while (lineStart <= fileText.size())
        {
            size_t lineEnd = fileText.find('\n', lineStart);
            if (lineEnd == std::string_view::npos)
            {
                lineEnd = fileText.size();
            }
            std::string_view line = fileText.substr(lineStart, lineEnd - lineStart);
            if (const size_t comment = line.find('#'); comment != std::string_view::npos)
            {
                line = line.substr(0, comment);
            }
            if (const size_t equals = line.find('='); equals != std::string_view::npos)
            {
                if (trimmed(line.substr(0, equals)) == key)
                {
                    const std::string_view value = trimmed(line.substr(equals + 1));
                    if (!value.empty())
                    {
                        values.emplace_back(value);
                    }
                }
            }
            lineStart = lineEnd + 1;
        }
        return values;
    }

    // What may turn the validation layer's handle wrapping back on despite the setting core::Device chains, or
    // nullopt. A non-empty environment variable wins over every file, in both directions; otherwise any value in any
    // of the files that may turn wrapping on counts (the layer may read only one of them; this check is cautious and
    // counts them all).
    inline std::optional<std::string> uniqueHandlesTurnedOnBy(const UniqueHandlesSettings& settings)
    {
        if (settings.environment && !settings.environment->value.empty())
        {
            if (!mayTurnOn(settings.environment->value))
            {
                return std::nullopt;
            }
            return "the environment variable " + settings.environment->name + "=" + settings.environment->value;
        }
        for (const SettingsFile& file : settings.files)
        {
            for (const std::string& value : settingValues(file.text, kUniqueHandlesFileKey))
            {
                if (mayTurnOn(value))
                {
                    return std::string(kUniqueHandlesFileKey) + " = " + value + " in " + file.path;
                }
            }
        }
        return std::nullopt;
    }

    // The environment variable for unique_handles and every vk_layer_settings.txt the layer may read: the files
    // vkconfig registers (REG_DWORD 0 values named by the path under HKLM, then HKCU,
    // Software\Khronos\Vulkan\Settings), VK_LAYER_SETTINGS_PATH (a folder gets vk_layer_settings.txt appended) and
    // the working directory's vk_layer_settings.txt. Files that cannot be read are left out. Never throws.
    UniqueHandlesSettings readUniqueHandlesSettings();
}
