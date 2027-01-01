#pragma once
#include "AssetDBExport.hpp"
#include "AssetGUID.hpp"
#include "AssetMetadata.hpp"
#include "PathMove.hpp"
#include "../resource/AssetTypes.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace asset
{
    struct AssetDatabaseEntry
    {
        AssetGUID guid;
        std::string path;
        resource::AssetType type = resource::AssetType::COUNT;
        std::string importSource;
        // For type == PluginAsset: the registered plugin type id (VK-1449).
        // Empty for built-in types. Persisted so plugin assets stay
        // classified in search/export when the owning plugin is absent.
        std::string pluginTypeId;
    };

    // What AssetDatabase::rebuildFromMetaFiles() found wrong. It changes no file.
    struct MetaFileProblems
    {
        std::vector<std::string> unreadable; // each .vfmeta that is there but gives no GUID
        // Each asset whose GUID the .vfmeta of another asset holds too. The database gives it to the one read last.
        std::vector<AssetDatabaseEntry> displaced;
        // What each .vfmeta says whose asset is not there (VK-1988). Not registered: nothing can load it.
        std::vector<AssetDatabaseEntry> orphaned;
        std::string failure; // where and why the scan stopped, when rebuildFromMetaFiles() returned false
    };

    // VK-1970: the path of one asset as everything that is loaded sees it. AssetDatabase::getPath() already knows the
    // new place while a file operation runs. Slots and texts are never freed, so a path that was read stays valid.
    struct AssetPathSlot
    {
        std::atomic<const std::string*> path{nullptr};
    };

    // Two assets on disk whose .vfmeta files hold one GUID. It belongs to the owner.
    struct SharedGuid
    {
        std::string path;
        std::string ownerPath;
    };

    // Compiled into the AssetDB DLL so the singleton state is shared across
    // every module (Serialization, World, Terrain, Animation, Audio, Import
    // and the executables). A StaticLib copy per DLL would give each module
    // its own empty database.
    //
    // C4251 (STL members need dll-interface) is safe to silence: the members
    // are private and only ever touched by code inside AssetDB.dll — clients
    // go through the exported member functions.
#pragma warning(push)
#pragma warning(disable : 4251)
    class VF_ASSETDB_API AssetDatabase
    {
    public:
        static AssetDatabase& instance();

        AssetDatabase(const AssetDatabase&) = delete;
        AssetDatabase& operator=(const AssetDatabase&) = delete;

        // Registration. pluginTypeId is the VK-1449 plugin type id when
        // type == PluginAsset; pass empty for built-in types.
        AssetGUID registerAsset(const std::string& path, resource::AssetType type,
                                const std::string& importSource = "",
                                const std::string& pluginTypeId = "");
        void registerAssetWithGUID(const AssetGUID& guid, const std::string& path,
                                   resource::AssetType type, const std::string& importSource = "",
                                   const std::string& pluginTypeId = "");
        // The same, but only while the asset that has the GUID is still at `owner`, or no asset has it when `owner` is
        // empty. False when another thread changed that since the caller asked with getPath().
        bool registerAssetIfOwnedBy(const std::optional<std::string>& owner, const AssetGUID& guid,
                                    const std::string& path, resource::AssetType type,
                                    const std::string& importSource, const std::string& pluginTypeId);
        void unregisterAsset(const AssetGUID& guid);

        // Lookups
        std::optional<std::string> getPath(const AssetGUID& guid) const;
        // Ignores case, as Windows does.
        std::optional<AssetGUID> getGUID(const std::string& path) const;
        // The GUID of the asset at `path` itself. Nothing when the path only leads to another asset, as the
        // path of a file does that was copied outside the editor together with its .vfmeta. A second path to the file
        // of the asset (a junction, a mapped drive) counts as its own once addPath() knows it.
        std::optional<AssetGUID> getOwnGUID(const std::string& path) const;
        // The path of another asset on disk that has this GUID. Nothing when `path` may have it.
        std::optional<std::string> otherAssetWithGUID(const AssetGUID& guid, const std::string& path) const;
        // VK-1933: the GUID that a new .vfmeta for `path` must hold: the one this session already gave out for the
        // path, else a new one. A second GUID would leave everything saved with the first one pointing nowhere.
        AssetGUID guidForNewMeta(const std::string& path) const;
        // The asset at `path` or, when that is a folder, every asset below it. Ignores case and looks at every
        // registered path.
        std::vector<AssetDatabaseEntry> getAssetsAt(const std::string& path) const;
        std::optional<AssetDatabaseEntry> getEntry(const AssetGUID& guid) const;
        std::vector<AssetDatabaseEntry> getAllAssets() const;
        std::vector<AssetDatabaseEntry> getAssetsByType(resource::AssetType type) const;
        size_t getAssetCount() const;

        // Path updates
        bool updatePath(const AssetGUID& guid, const std::string& newPath);
        // Lets one more path lead to a registered asset, which keeps its own. False when the path is known already, or
        // when no asset has the GUID (any more).
        bool addPath(const AssetGUID& guid, const std::string& path);
        // Undoes addPath() for `path` and everything below it, for files that are gone from there.
        void forgetExtraPathsAt(const std::string& path);

        // For AssetRef. pathSlot() has the path of the asset, or none while no asset has the GUID. The slot of a deleted
        // asset keeps its path for the references that have it. fixedPathSlot() keeps the given path for good.
        const AssetPathSlot& pathSlot(const AssetGUID& guid);
        const AssetPathSlot& fixedPathSlot(const std::string& path);
        // Lets every AssetRef see the assets at their new places. Only from the AssetLifecycle stage, when no frame
        // task runs. The result names each asset that is elsewhere now, but not those whose old and new path no AssetRef
        // ever gave: nothing can have them.
        std::vector<AssetPathChange> publishPathChanges();
        // The asset that was at `oldPath` before it moved, until another one is registered there. A file or a loaded
        // material may still name the old path. Only this session knows it.
        std::optional<AssetGUID> getMovedGUID(const std::string& oldPath) const;

        // Dependency graph
        void addDependency(const AssetGUID& from, const AssetGUID& to);
        void removeDependency(const AssetGUID& from, const AssetGUID& to);
        void clearDependencies(const AssetGUID& guid);
        void setDependencies(const AssetGUID& guid, const std::vector<AssetGUID>& deps);
        std::vector<AssetGUID> getDependencies(const AssetGUID& guid) const;
        std::vector<AssetGUID> getDependents(const AssetGUID& guid) const;

        // VK-1933: assets whose GUID no .vfmeta on disk holds, because the write failed or the asset is not there yet.
        // Kept here because AssetRef::fromPath runs in several DLLs; AssetDatabaseServiceImpl writes them later and
        // tells the user.
        void noteMetaNotSaved(const AssetGUID& guid);
        void noteMetaSaved(const AssetGUID& guid);
        std::vector<AssetDatabaseEntry> getAssetsWithoutSavedMeta() const;
        // The same for assets that share a GUID: registerFromMeta() finds them, AssetDatabaseServiceImpl tells the user.
        void noteSharedGuid(const std::string& path, const std::string& ownerPath);
        std::vector<SharedGuid> takeSharedGuids();

        // Persistence. The .vfmeta files are the truth; the index (assetdb.json) only helps to recover the GUID of a
        // .vfmeta that is gone or damaged (AssetMetadataRecovery.hpp).
        bool saveIndex(const std::string& projectRoot) const;
        // The assets of the last saved index, with absolute paths. Empty when there is none or it cannot be read. A
        // path that two GUIDs claim is left out. Does not touch the database.
        static std::vector<AssetDatabaseEntry> readIndex(const std::string& projectRoot);
        bool rebuildFromMetaFiles(const std::string& searchRoot, MetaFileProblems* problems = nullptr);
        // False when the last rebuildFromMetaFiles() stopped early, so the database holds only a part of the project
        // (VK-1976): the saved index and the dependency lists in the .vfmeta files know more, so nobody writes them.
        bool scanWasComplete() const;

        // The form every stored path has: "/" between the parts and none at the end.
        static std::string normalizePath(const std::string& path);

        // Resolve a (possibly project-relative) path to a normalized absolute
        // forward-slash path using the project root. "" for empty input;
        // falls back to normalizePath(path) when no project root is set.
        std::string resolveAssetPath(const std::string& path) const;

        // Looks for the .vfmeta of an asset that is not registered, beside every registered asset and in the project
        // folder, and registers it. One look counts for every GUID and is made again only after something was registered,
        // moved or deleted: it reads all the .vfmeta files, and a missing asset is asked for in every frame.
        std::optional<std::string> tryResolveByMetaScan(const AssetGUID& guid);

        void clear();

    private:
        AssetDatabase();

        std::string lastSearchRoot;
        std::string projectRoot;   // normalized project root for relative-path resolution
        bool scanComplete = true;

        std::unordered_map<AssetGUID, AssetDatabaseEntry, AssetGUID::Hash> guidToEntry;
        std::unordered_map<std::string, AssetGUID> pathToGuid; // keyed by resource::foldedPathKey of the normalized path
        std::unordered_set<AssetGUID, AssetGUID::Hash> guidsWithoutSavedMeta;
        std::vector<SharedGuid> sharedGuids;

        struct PathSlots;
        PathSlots& pathSlots; // never freed: an AssetRef may resolve at exit
        std::unordered_map<AssetGUID, std::string, AssetGUID::Hash> pathsBeforeMove; // what the slots still say
        std::unordered_map<std::string, AssetGUID> movedFrom; // keyed like pathToGuid
        std::atomic<bool> pathsChanged = false;

        // For tryResolveByMetaScan().
        std::unordered_map<AssetGUID, AssetDatabaseEntry, AssetGUID::Hash> unregisteredMetas; // what the last scan found
        uint64_t registrationCount = 1; // raised with everything that may give a scan another result
        uint64_t scannedAtCount = 0;
        std::mutex metaScanMutex; // before dbMutex
        void scanUnregisteredMetas(); // with metaScanMutex held

        // With dbMutex held.
        void showPath(const AssetGUID& guid, const std::string& path);
        void retirePath(const AssetGUID& guid);
        void forgetPaths();

        // Dependency graph: from -> set of targets
        std::unordered_map<AssetGUID, std::unordered_set<AssetGUID, AssetGUID::Hash>, AssetGUID::Hash> dependencies;
        // Reverse dependency graph: to -> set of dependents
        std::unordered_map<AssetGUID, std::unordered_set<AssetGUID, AssetGUID::Hash>, AssetGUID::Hash> dependents;

        mutable std::shared_mutex dbMutex;
    };
#pragma warning(pop)
}
