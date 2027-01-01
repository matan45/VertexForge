#pragma once
#include "AssetGUID.hpp"
#include <string>
#include <vector>

namespace asset
{
    class DependencyScanner
    {
    public:
        // Scan all registered assets and rebuild the full dependency graph.
        static void scanAll(const std::string& projectRoot);

        // Scan a single asset, update its dependencies in the AssetDatabase and
        // its .vfmeta sidecar (rewritten only when the dependency list changed).
        // The .vfmeta stays as it is while the database holds only a part of the
        // project (AssetDatabase::scanWasComplete), and an asset that is gone or
        // cannot be read keeps the dependencies it had. A world also depends on
        // what the entities in its sector files use.
        // Returns the computed dependency list (empty for non-container assets).
        static std::vector<AssetGUID> scanAsset(const AssetGUID& guid, const std::string& assetPath,
                                                const std::string& projectRoot);
    };
}
