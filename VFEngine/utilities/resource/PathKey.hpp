#pragma once

#include <string>
#include <string_view>

namespace resource
{
    // VK-1972: the form in which two spellings of one Windows path are equal: '/' between the parts, ASCII letters in
    // lower case. Only for comparing and as a map key: what is stored and shown keeps the spelling on disk. Other
    // letters stay as they are, as in launch::componentEquals.
    inline std::string foldedPathKey(std::string_view path)
    {
        std::string key(path);
        for (char& c : key)
        {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return key;
    }
}
