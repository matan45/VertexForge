#pragma once
#include "AssetDatabase.hpp"
#include "../launch/ProjectPathRules.hpp"
#include <string>

namespace asset
{
    // VK-1898: whether two paths name one asset. A .vfVFX keeps the path as its author wrote it (project-relative),
    // notifications carry the database's absolute one, and a moved file keeps its GUID under both spellings.
    // The case does not count, as for Windows, which opens the file under either spelling. Never touches the disk.
    // Never AssetRef::fromPath here: it registers a path it does not know.
    inline bool isSameAsset(const std::string& a, const std::string& b)
    {
        if (a.empty() || b.empty()) return false;

        const auto& database = AssetDatabase::instance();
        const std::string first = database.resolveAssetPath(a);
        const std::string second = database.resolveAssetPath(b);
        if (launch::componentEquals(first, second)) return true;

        const auto guid = database.getGUIDIgnoringCase(first);
        return guid.has_value() && guid == database.getGUIDIgnoringCase(second);
    }
}
