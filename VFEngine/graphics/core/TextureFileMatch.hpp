#pragma once

#include "TextureKey.hpp"
#include "asset/AssetDatabase.hpp"
#include "launch/ProjectPathRules.hpp"
#include <filesystem>
#include <string>
#include <utility>

namespace core
{
    // One texture file, looked for among many GPU copies (VK-1923). Each copy keeps the GUID that its file had when it
    // was loaded, so a search looks one GUID up. asset::isSameAsset looks two up for every copy: leaving a scene took
    // 100 ms a frame that way.
    class TextureFileMatch
    {
    private:
        std::string path;
        std::filesystem::path resolvedPath;
        asset::AssetGUID guid; // invalid when the database does not know the file

    public:
        explicit TextureFileMatch(std::string filePath)
            : path(std::move(filePath)), resolvedPath(asset::AssetDatabase::instance().resolveAssetPath(path)),
              guid(guidOf(path))
        {
        }

        static asset::AssetGUID guidOf(const std::string& path)
        {
            const auto& database = asset::AssetDatabase::instance();
            return database.getGUIDIgnoringCase(database.resolveAssetPath(path)).value_or(asset::AssetGUID::invalid());
        }

        // keyGuid = guidOf the key's path when it was loaded.
        bool matches(const TextureKey& key, const asset::AssetGUID& keyGuid) const
        {
            if (key.pathView() == path) return true;
            if (guid.isValid() && keyGuid.isValid())
            {
                if (guid == keyGuid) return true;
                // A file that was deleted and imported again has a new GUID. Only one of the same name can be that file,
                // which spares the others the slow comparison.
                if (!launch::componentEquals(std::filesystem::path(key.path()).filename(), resolvedPath.filename()))
                    return false;
            }
            return launch::componentEquals(asset::AssetDatabase::instance().resolveAssetPath(key.path()), resolvedPath);
        }
    };
}
