#pragma once
#include "AssetDatabase.hpp"
#include <string>

namespace asset
{
    // VK-1898: whether two paths name one asset. A .vfVFX keeps the path as its author wrote it (project-relative),
    // notifications carry the database's absolute one, and a moved file keeps its GUID under both spellings.
    // Never AssetRef::fromPath here: it registers a path it does not know.
    inline bool isSameAsset(const std::string& a, const std::string& b)
    {
        if (a.empty() || b.empty()) return false;

        const auto& database = AssetDatabase::instance();
        const std::string first = database.resolveAssetPath(a);
        const std::string second = database.resolveAssetPath(b);
        if (first == second) return true;

        const auto guid = database.getGUID(first);
        return guid.has_value() && guid == database.getGUID(second);
    }
}
