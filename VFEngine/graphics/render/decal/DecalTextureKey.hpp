#pragma once
#include "asset/AssetPathMatch.hpp"
#include <string>

namespace render::decal
{
    // The texture sets of the decal pipeline are cached under their three paths. An empty path means the fallback.
    inline std::string makeDecalTextureKey(const std::string& albedo, const std::string& normal, const std::string& orm)
    {
        return albedo + "|" + normal + "|" + orm;
    }

    // VK-1900: whether one of the three paths in key names the asset at path.
    inline bool decalKeyUsesTexture(const std::string& key, const std::string& path)
    {
        size_t begin = 0;
        while (true)
        {
            const size_t end = key.find('|', begin);
            const size_t length = end == std::string::npos ? std::string::npos : end - begin;
            if (asset::isSameAsset(key.substr(begin, length), path)) return true;
            if (end == std::string::npos) return false;
            begin = end + 1;
        }
    }
}
