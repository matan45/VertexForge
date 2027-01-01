#pragma once

#include "AssetGUID.hpp"
#include "../resource/AssetTypes.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace asset
{
    // One file or folder that moved.
    struct PathMove
    {
        std::string from;
        std::string to;
    };

    // One asset whose path is another now.
    struct AssetPathChange
    {
        AssetGUID guid;
        resource::AssetType type = resource::AssetType::COUNT;
        std::string oldPath;
        std::string newPath;
        bool newPathWasShown = false; // an AssetRef gave newPath before: a cache may hold another asset under it
    };

    // Gives what `cache` holds under the old path of an asset the new one as its key. `drop` first removes what is still
    // there under that key.
    template <typename Cache, typename Drop>
    void renameKeys(Cache& cache, std::span<const AssetPathChange> changes, Drop drop)
    {
        // All out before the first goes in: two assets may have swapped their names.
        std::vector<typename Cache::node_type> moved;
        for (const AssetPathChange& change : changes)
        {
            if (auto entry = cache.extract(change.oldPath))
            {
                entry.key() = change.newPath;
                moved.push_back(std::move(entry));
            }
        }
        for (auto& entry : moved)
        {
            if (cache.contains(entry.key()))
                drop(entry.key());
            cache.insert(std::move(entry));
        }
    }

    // The moves that take everything back.
    inline std::vector<PathMove> reversedMoves(std::span<const PathMove> moves)
    {
        std::vector<PathMove> back;
        back.reserve(moves.size());
        for (size_t i = moves.size(); i > 0; --i)
            back.push_back({moves[i - 1].to, moves[i - 1].from});
        return back;
    }
}
