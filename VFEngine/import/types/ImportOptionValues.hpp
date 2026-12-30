#pragma once

#include "config/Config.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <variant>

// Internal to Import.dll. VK-1847: reading an importer's declared options into its settings struct. Each resolve*
// takes the option when it is set (with the right type), else the value the caller put into the struct, and stores
// the value actually used back into the options, so that the .vfmeta records it.
namespace types
{
    using OptionValues = std::map<std::string, importConfig::ImportOptionValue>;

    template <typename T>
    struct Range
    {
        T min;
        T max;
    };

    inline void resolveBool(OptionValues& options, const char* key, bool& value)
    {
        const auto it = options.find(key);
        if (it != options.end() && std::holds_alternative<bool>(it->second))
            value = std::get<bool>(it->second);
        options[key] = value;
    }

    inline void resolveUInt(OptionValues& options, const char* key, uint32_t& value, Range<uint32_t> range)
    {
        int64_t resolved = value;
        const auto it = options.find(key);
        if (it != options.end() && std::holds_alternative<int32_t>(it->second))
            resolved = std::get<int32_t>(it->second);
        value = static_cast<uint32_t>(std::clamp<int64_t>(resolved, range.min, range.max));
        options[key] = static_cast<int32_t>(value);
    }

    // Every 32-bit pattern is a valid seed; the option channel holds it as int32_t.
    inline void resolveSeed(OptionValues& options, const char* key, uint32_t& value)
    {
        const auto it = options.find(key);
        if (it != options.end() && std::holds_alternative<int32_t>(it->second))
            value = static_cast<uint32_t>(std::get<int32_t>(it->second));
        options[key] = static_cast<int32_t>(value);
    }

    inline void resolveFloat(OptionValues& options, const char* key, float& value, Range<float> range)
    {
        const auto it = options.find(key);
        if (it != options.end())
        {
            if (std::holds_alternative<float>(it->second))
                value = std::get<float>(it->second);
            else if (std::holds_alternative<int32_t>(it->second)) // a hand-written "1" in JSON
                value = static_cast<float>(std::get<int32_t>(it->second));
        }
        value = std::clamp(value, range.min, range.max);
        options[key] = value;
    }

    template <typename TEnum>
    void resolveEnum(OptionValues& options, const char* key, TEnum& value, TEnum last)
    {
        uint32_t index = static_cast<uint32_t>(value);
        resolveUInt(options, key, index, {0, static_cast<uint32_t>(last)});
        value = static_cast<TEnum>(index);
    }
}
