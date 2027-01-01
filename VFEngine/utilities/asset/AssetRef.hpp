#pragma once
#include "AssetGUID.hpp"
#include <string>

namespace asset
{
    struct AssetPathSlot;

    class AssetRef
    {
    public:
        AssetRef() = default;
        explicit AssetRef(const AssetGUID& guid) : guid(guid) {}

        static AssetRef fromGUID(const AssetGUID& guid) { return AssetRef(guid); }
        // Keeps this path whatever the database says, and does not follow a move.
        static AssetRef fromGUIDAndPath(const AssetGUID& guid, const std::string& path);
        static AssetRef fromPath(const std::string& path);
        static AssetRef fromHexString(const std::string& hex);
        static AssetRef invalid() { return AssetRef(); }

        bool isValid() const { return guid.isValid(); }
        AssetGUID getGUID() const { return guid; }

        // The path of the asset, empty while nobody knows it. Any thread, also at once on one shared reference. The
        // string is never freed. After a move the next call gives the new path, but only from the AssetLifecycle stage
        // on (AssetDatabase::publishPathChanges), so a frame sees one path (VK-1970).
        const std::string& resolve() const;

        // Serialize to/from hex string for JSON
        std::string toHexString() const { return guid.toString(); }

        bool operator==(const AssetRef& other) const { return guid == other.guid; }
        bool operator!=(const AssetRef& other) const { return guid != other.guid; }
        bool operator<(const AssetRef& other) const { return guid < other.guid; }

        struct Hash
        {
            size_t operator()(const AssetRef& ref) const
            {
                return AssetGUID::Hash{}(ref.guid);
            }
        };

    private:
        AssetGUID guid;
        mutable const AssetPathSlot* slot = nullptr; // found by the first resolve()
    };
}
