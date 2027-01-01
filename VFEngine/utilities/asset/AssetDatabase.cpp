#include "AssetDatabase.hpp"
#include "AssetMetadataSerializer.hpp"
#include "../launch/EditorStateDirectory.hpp"
#include "../launch/ProjectPathRules.hpp"
#include "../print/Log.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../resource/PathKey.hpp"
#include "../resource/VFSHelpers.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <forward_list>
#include <utility>

namespace fs = std::filesystem;

namespace asset
{
    using json = nlohmann::json;

    namespace
    {
        // Both normalized.
        bool samePath(const std::string& a, const std::string& b)
        {
            return launch::componentEquals(fs::path(a), fs::path(b));
        }

        // The key of pathToGuid. An entry keeps the spelling on disk.
        std::string keyOf(const std::string& normalizedPath)
        {
            return resource::foldedPathKey(normalizedPath);
        }

        // Also when a junction or a mapped drive gives one file two paths.
        bool sameFile(const std::string& a, const std::string& b)
        {
            std::error_code ec;
            return samePath(a, b) || fs::equivalent(fs::path(a), fs::path(b), ec);
        }

        // Whether `known` is `wanted` or lies below it. "props" is not a folder of "props2/crate.vfMesh".
        bool liesAt(const std::string& known, const std::string& wanted, const fs::path& wantedPath)
        {
            if (known.size() < wanted.size()) return false;
            if (known.size() > wanted.size() && known[wanted.size()] != '/') return false;
            return launch::componentEquals(fs::path(known.substr(0, wanted.size())), wantedPath);
        }
    }

    struct AssetDatabase::PathSlots
    {
        // The nodes of these containers never move.
        std::unordered_map<AssetGUID, std::forward_list<AssetPathSlot>, AssetGUID::Hash> byGuid; // see retirePath()
        std::unordered_map<std::string, AssetPathSlot> fixed;
        std::unordered_set<std::string> texts;

        const std::string* keep(const std::string& path) { return &*texts.insert(path).first; }
    };

    AssetDatabase::AssetDatabase()
        : pathSlots(*new PathSlots())
    {
    }

    AssetDatabase& AssetDatabase::instance()
    {
        static AssetDatabase db;
        return db;
    }

    std::string AssetDatabase::normalizePath(const std::string& path)
    {
        std::string normalized = path;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        while (!normalized.empty() && normalized.back() == '/')
        {
            normalized.pop_back();
        }
        return normalized;
    }

    std::string AssetDatabase::resolveAssetPath(const std::string& path) const
    {
        if (path.empty()) return "";

        // Convert separators first so is_absolute / lexically_normal behave
        // consistently regardless of input slash style.
        std::string converted = path;
        std::replace(converted.begin(), converted.end(), '\\', '/');

        fs::path p(converted);
        if (p.is_absolute())
        {
            return normalizePath(converted);
        }

        std::string root;
        {
            std::shared_lock lock(dbMutex);
            root = projectRoot;
        }

        if (root.empty())
        {
            // No project loaded yet: preserve legacy behavior.
            return normalizePath(converted);
        }

        fs::path resolved = (fs::path(root) / p).lexically_normal();
        return normalizePath(resolved.string());
    }

    AssetGUID AssetDatabase::registerAsset(const std::string& path, resource::AssetType type,
                                           const std::string& importSource,
                                           const std::string& pluginTypeId)
    {
        std::string normalizedPath = normalizePath(path);
        const std::string key = keyOf(normalizedPath);

        std::unique_lock lock(dbMutex);

        // Check if already registered. The path may also lead to an asset elsewhere (getOwnGUID).
        if (const auto it = pathToGuid.find(key); it != pathToGuid.end())
        {
            const auto entry = guidToEntry.find(it->second);
            if (entry != guidToEntry.end() && samePath(entry->second.path, normalizedPath)) return it->second;
        }

        AssetGUID guid = AssetGUID::generate();

        AssetDatabaseEntry entry;
        entry.guid = guid;
        entry.path = normalizedPath;
        entry.type = type;
        entry.importSource = importSource;
        entry.pluginTypeId = pluginTypeId;

        guidToEntry[guid] = entry;
        pathToGuid[key] = guid;
        movedFrom.erase(key);
        ++registrationCount;

        return guid;
    }

    void AssetDatabase::registerAssetWithGUID(const AssetGUID& guid, const std::string& path,
                                              resource::AssetType type, const std::string& importSource,
                                              const std::string& pluginTypeId)
    {
        std::string normalizedPath = normalizePath(path);

        std::unique_lock lock(dbMutex);

        AssetDatabaseEntry entry;
        entry.guid = guid;
        entry.path = normalizedPath;
        entry.type = type;
        entry.importSource = importSource;
        entry.pluginTypeId = pluginTypeId;

        guidToEntry[guid] = entry;
        pathToGuid[keyOf(normalizedPath)] = guid;
        showPath(guid, normalizedPath);
        ++registrationCount;
    }

    bool AssetDatabase::registerAssetIfOwnedBy(const std::optional<std::string>& owner, const AssetGUID& guid,
                                               const std::string& path, resource::AssetType type,
                                               const std::string& importSource, const std::string& pluginTypeId)
    {
        AssetDatabaseEntry entry{guid, normalizePath(path), type, importSource, pluginTypeId};

        std::unique_lock lock(dbMutex);
        const auto current = guidToEntry.find(guid);
        if (current == guidToEntry.end() ? owner.has_value() : owner != current->second.path) return false;

        pathToGuid[keyOf(entry.path)] = guid;
        showPath(guid, entry.path);
        guidToEntry[guid] = std::move(entry);
        ++registrationCount;
        return true;
    }

    void AssetDatabase::unregisterAsset(const AssetGUID& guid)
    {
        std::unique_lock lock(dbMutex);

        auto it = guidToEntry.find(guid);
        if (it == guidToEntry.end()) return;

        // Also the paths that addPath() added.
        std::erase_if(pathToGuid, [&guid](const auto& known) { return known.second == guid; });
        guidToEntry.erase(it);
        guidsWithoutSavedMeta.erase(guid);
        retirePath(guid);
        ++registrationCount; // its copy counts from now on

        // Clean up dependency graph
        if (auto depIt = dependencies.find(guid); depIt != dependencies.end())
        {
            for (const auto& target : depIt->second)
            {
                if (auto revIt = dependents.find(target); revIt != dependents.end())
                {
                    revIt->second.erase(guid);
                    if (revIt->second.empty()) dependents.erase(revIt);
                }
            }
            dependencies.erase(depIt);
        }

        if (auto revIt = dependents.find(guid); revIt != dependents.end())
        {
            for (const auto& source : revIt->second)
            {
                if (auto depIt = dependencies.find(source); depIt != dependencies.end())
                {
                    depIt->second.erase(guid);
                    if (depIt->second.empty()) dependencies.erase(depIt);
                }
            }
            dependents.erase(revIt);
        }
    }

    std::optional<std::string> AssetDatabase::getPath(const AssetGUID& guid) const
    {
        std::shared_lock lock(dbMutex);
        auto it = guidToEntry.find(guid);
        if (it == guidToEntry.end()) return std::nullopt;
        return it->second.path;
    }

    std::optional<AssetGUID> AssetDatabase::getGUID(const std::string& path) const
    {
        const std::string key = keyOf(normalizePath(path));
        std::shared_lock lock(dbMutex);
        auto it = pathToGuid.find(key);
        if (it == pathToGuid.end()) return std::nullopt;
        return it->second;
    }

    std::optional<AssetGUID> AssetDatabase::getOwnGUID(const std::string& path) const
    {
        // When two .vfmeta files held one GUID, both paths lead to it, but it belongs to one of the assets only.
        const auto known = getGUID(path);
        const auto owner = known ? getPath(*known) : std::nullopt;
        return owner && sameFile(*owner, normalizePath(path)) ? known : std::nullopt;
    }

    std::optional<std::string> AssetDatabase::otherAssetWithGUID(const AssetGUID& guid, const std::string& path) const
    {
        const auto owner = getPath(guid);
        std::error_code ec;
        if (!owner || sameFile(*owner, normalizePath(path)) || !fs::exists(*owner, ec)) return std::nullopt;
        return owner;
    }

    AssetGUID AssetDatabase::guidForNewMeta(const std::string& path) const
    {
        const auto own = getOwnGUID(path);
        return own ? *own : AssetGUID::generate();
    }

    std::vector<AssetDatabaseEntry> AssetDatabase::getAssetsAt(const std::string& path) const
    {
        const std::string wanted = normalizePath(path);
        std::vector<AssetDatabaseEntry> result;
        if (wanted.empty()) return result;

        const fs::path wantedPath(wanted);
        std::shared_lock lock(dbMutex);
        for (const auto& [guid, entry] : guidToEntry)
        {
            if (liesAt(entry.path, wanted, wantedPath)) result.push_back(entry);
        }
        return result;
    }

    void AssetDatabase::noteMetaNotSaved(const AssetGUID& guid)
    {
        std::unique_lock lock(dbMutex);
        guidsWithoutSavedMeta.insert(guid);
    }

    void AssetDatabase::noteMetaSaved(const AssetGUID& guid)
    {
        std::unique_lock lock(dbMutex);
        guidsWithoutSavedMeta.erase(guid);
    }

    std::vector<AssetDatabaseEntry> AssetDatabase::getAssetsWithoutSavedMeta() const
    {
        std::shared_lock lock(dbMutex);
        std::vector<AssetDatabaseEntry> result;
        for (const AssetGUID& guid : guidsWithoutSavedMeta)
        {
            if (const auto it = guidToEntry.find(guid); it != guidToEntry.end()) result.push_back(it->second);
        }
        return result;
    }

    void AssetDatabase::noteSharedGuid(const std::string& path, const std::string& ownerPath)
    {
        std::unique_lock lock(dbMutex);
        sharedGuids.push_back({path, ownerPath});
    }

    std::vector<SharedGuid> AssetDatabase::takeSharedGuids()
    {
        std::unique_lock lock(dbMutex);
        return std::exchange(sharedGuids, {});
    }

    std::optional<AssetDatabaseEntry> AssetDatabase::getEntry(const AssetGUID& guid) const
    {
        std::shared_lock lock(dbMutex);
        auto it = guidToEntry.find(guid);
        if (it == guidToEntry.end()) return std::nullopt;
        return it->second;
    }

    std::vector<AssetDatabaseEntry> AssetDatabase::getAllAssets() const
    {
        std::shared_lock lock(dbMutex);
        std::vector<AssetDatabaseEntry> result;
        result.reserve(guidToEntry.size());
        for (const auto& [guid, entry] : guidToEntry)
        {
            result.push_back(entry);
        }
        return result;
    }

    std::vector<AssetDatabaseEntry> AssetDatabase::getAssetsByType(resource::AssetType type) const
    {
        std::shared_lock lock(dbMutex);
        std::vector<AssetDatabaseEntry> result;
        for (const auto& [guid, entry] : guidToEntry)
        {
            if (entry.type == type) result.push_back(entry);
        }
        return result;
    }

    size_t AssetDatabase::getAssetCount() const
    {
        std::shared_lock lock(dbMutex);
        return guidToEntry.size();
    }

    bool AssetDatabase::updatePath(const AssetGUID& guid, const std::string& newPath)
    {
        std::string normalizedNew = normalizePath(newPath);
        const std::string newKey = keyOf(normalizedNew);

        std::unique_lock lock(dbMutex);

        auto it = guidToEntry.find(guid);
        if (it == guidToEntry.end()) return false;

        const std::string oldKey = keyOf(it->second.path);
        const auto owner = pathToGuid.find(oldKey);
        const bool ownsPath = owner != pathToGuid.end() && owner->second == guid;
        if (ownsPath)
            pathToGuid.erase(owner);
        pathsBeforeMove.try_emplace(guid, it->second.path);
        movedFrom[oldKey] = guid;
        movedFrom.erase(newKey);
        pathsChanged.store(true, std::memory_order_release);
        it->second.path = normalizedNew;
        // Two GUIDs may name one path: the one that it leads to stays the same after a move.
        if (ownsPath || !pathToGuid.contains(newKey))
            pathToGuid[newKey] = guid;
        ++registrationCount;

        return true;
    }

    bool AssetDatabase::addPath(const AssetGUID& guid, const std::string& path)
    {
        const std::string key = keyOf(normalizePath(path));
        std::unique_lock lock(dbMutex);
        // Another thread may have unregistered the asset since the caller asked for it.
        return guidToEntry.contains(guid) && pathToGuid.emplace(key, guid).second;
    }

    void AssetDatabase::forgetExtraPathsAt(const std::string& path)
    {
        const std::string wanted = normalizePath(path);
        if (wanted.empty()) return;

        const fs::path wantedPath(wanted);
        std::unique_lock lock(dbMutex);
        std::erase_if(pathToGuid, [&](const auto& known)
        {
            const auto entry = guidToEntry.find(known.second);
            const bool own = entry != guidToEntry.end() && keyOf(entry->second.path) == known.first;
            return !own && liesAt(known.first, wanted, wantedPath);
        });
    }

    const AssetPathSlot& AssetDatabase::pathSlot(const AssetGUID& guid)
    {
        std::unique_lock lock(dbMutex);
        auto& slots = pathSlots.byGuid[guid];
        if (slots.empty())
        {
            slots.emplace_front();
            if (const auto entry = guidToEntry.find(guid); entry != guidToEntry.end())
                slots.front().path.store(pathSlots.keep(entry->second.path), std::memory_order_release);
        }
        return slots.front();
    }

    const AssetPathSlot& AssetDatabase::fixedPathSlot(const std::string& path)
    {
        std::unique_lock lock(dbMutex);
        const auto [slot, isNew] = pathSlots.fixed.try_emplace(path);
        if (isNew)
            slot->second.path.store(&slot->first, std::memory_order_release);
        return slot->second;
    }

    void AssetDatabase::showPath(const AssetGUID& guid, const std::string& path)
    {
        movedFrom.erase(keyOf(path));

        const auto slots = pathSlots.byGuid.find(guid);
        if (slots == pathSlots.byGuid.end()) return;

        for (AssetPathSlot& slot : slots->second)
        {
            const std::string* shown = slot.path.load(std::memory_order_acquire);
            if (!shown)
            {
                slot.path.store(pathSlots.keep(path), std::memory_order_release); // a reference waited for it
            }
            else if (*shown != path)
            {
                pathsBeforeMove.try_emplace(guid, *shown);
                pathsChanged.store(true, std::memory_order_release);
            }
        }
    }

    // The asset is gone. Its references keep the path, which an undo makes right again. The next ones get a slot of
    // their own, so that they look for a copy with the same GUID (VK-1930).
    void AssetDatabase::retirePath(const AssetGUID& guid)
    {
        const auto slots = pathSlots.byGuid.find(guid);
        if (slots != pathSlots.byGuid.end() && slots->second.front().path.load(std::memory_order_acquire))
            slots->second.emplace_front();
    }

    void AssetDatabase::forgetPaths()
    {
        for (auto& [guid, slots] : pathSlots.byGuid)
        {
            for (AssetPathSlot& slot : slots)
                slot.path.store(nullptr, std::memory_order_release);
        }
        pathsBeforeMove.clear();
        movedFrom.clear();
    }

    std::vector<AssetPathChange> AssetDatabase::publishPathChanges()
    {
        std::vector<AssetPathChange> changes;
        if (!pathsChanged.load(std::memory_order_acquire)) return changes; // every frame but few

        std::unique_lock lock(dbMutex);
        pathsChanged.store(false, std::memory_order_release);
        for (const auto& [guid, oldPath] : pathsBeforeMove)
        {
            const auto entry = guidToEntry.find(guid);
            if (entry == guidToEntry.end()) continue; // deleted meanwhile

            const std::string& newPath = entry->second.path;
            const bool newPathWasShown = pathSlots.texts.contains(newPath);
            if (const auto slots = pathSlots.byGuid.find(guid); slots != pathSlots.byGuid.end())
            {
                for (AssetPathSlot& slot : slots->second)
                    slot.path.store(pathSlots.keep(newPath), std::memory_order_release);
            }
            if (newPath != oldPath && (newPathWasShown || pathSlots.texts.contains(oldPath)))
                changes.push_back({guid, entry->second.type, oldPath, newPath, newPathWasShown});
        }
        pathsBeforeMove.clear();
        return changes;
    }

    std::optional<AssetGUID> AssetDatabase::getMovedGUID(const std::string& oldPath) const
    {
        const std::string key = keyOf(normalizePath(oldPath));
        std::shared_lock lock(dbMutex);
        const auto it = movedFrom.find(key);
        return it != movedFrom.end() && guidToEntry.contains(it->second) ? std::optional(it->second) : std::nullopt;
    }

    void AssetDatabase::addDependency(const AssetGUID& from, const AssetGUID& to)
    {
        std::unique_lock lock(dbMutex);
        dependencies[from].insert(to);
        dependents[to].insert(from);
    }

    void AssetDatabase::removeDependency(const AssetGUID& from, const AssetGUID& to)
    {
        std::unique_lock lock(dbMutex);

        if (auto it = dependencies.find(from); it != dependencies.end())
        {
            it->second.erase(to);
            if (it->second.empty()) dependencies.erase(it);
        }

        if (auto it = dependents.find(to); it != dependents.end())
        {
            it->second.erase(from);
            if (it->second.empty()) dependents.erase(it);
        }
    }

    void AssetDatabase::clearDependencies(const AssetGUID& guid)
    {
        std::unique_lock lock(dbMutex);

        // Remove forward deps
        if (auto it = dependencies.find(guid); it != dependencies.end())
        {
            for (const auto& target : it->second)
            {
                if (auto revIt = dependents.find(target); revIt != dependents.end())
                {
                    revIt->second.erase(guid);
                    if (revIt->second.empty()) dependents.erase(revIt);
                }
            }
            dependencies.erase(it);
        }
    }

    void AssetDatabase::setDependencies(const AssetGUID& guid, const std::vector<AssetGUID>& deps)
    {
        // Clear existing forward deps first (without lock, clearDependencies acquires it)
        clearDependencies(guid);

        std::unique_lock lock(dbMutex);
        for (const auto& dep : deps)
        {
            dependencies[guid].insert(dep);
            dependents[dep].insert(guid);
        }
    }

    std::vector<AssetGUID> AssetDatabase::getDependencies(const AssetGUID& guid) const
    {
        std::shared_lock lock(dbMutex);
        auto it = dependencies.find(guid);
        if (it == dependencies.end()) return {};
        return {it->second.begin(), it->second.end()};
    }

    std::vector<AssetGUID> AssetDatabase::getDependents(const AssetGUID& guid) const
    {
        std::shared_lock lock(dbMutex);
        auto it = dependents.find(guid);
        if (it == dependents.end()) return {};
        return {it->second.begin(), it->second.end()};
    }

    bool AssetDatabase::saveIndex(const std::string& projectRoot) const
    {
        try
        {
            const fs::path root(projectRoot);
            json assets = json::object();
            {
                std::shared_lock lock(dbMutex);
                for (const auto& [guid, entry] : guidToEntry)
                {
                    // Two GUIDs may name one path; only the one that the path leads to is worth keeping.
                    const auto owner = pathToGuid.find(keyOf(entry.path));
                    if (owner == pathToGuid.end() || owner->second != guid) continue;

                    // Relative, so that the index still fits after the project folder was moved.
                    const auto inside = launch::lexicallyRelativeInside(root, fs::path(entry.path));

                    json asset;
                    asset["path"] = inside ? inside->generic_string() : entry.path;
                    asset["type"] = resource::assetTypeName(entry.type);
                    if (!entry.importSource.empty())
                    {
                        asset["importSource"] = entry.importSource;
                    }
                    if (!entry.pluginTypeId.empty())
                    {
                        asset["pluginTypeId"] = entry.pluginTypeId;
                    }
                    assets[guid.toString()] = std::move(asset);
                }
            }

            const size_t count = assets.size();
            json index;
            index["version"] = 2;
            index["assets"] = std::move(assets);

            std::string error;
            if (!resource::writeTextFileAtomically(root / "assetdb.json", index.dump(2), error))
            {
                vfLogError("Failed to save asset database index: {}", error);
                return false;
            }
            vfLogInfo("Saved asset database index with {} assets", count);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to save asset database index: {}", e.what());
            return false;
        }
    }

    std::vector<AssetDatabaseEntry> AssetDatabase::readIndex(const std::string& projectRoot)
    {
        try
        {
            const fs::path root(projectRoot);
            const fs::path indexPath = root / "assetdb.json";
            if (!fs::exists(indexPath)) return {};

            const json index = resource::readJsonFile(indexPath.string());

            std::vector<AssetDatabaseEntry> entries;
            std::unordered_map<fs::path::string_type, uint32_t> claims;
            for (const auto& [guidText, asset] : index.at("assets").items())
            {
                AssetDatabaseEntry entry;
                entry.guid = AssetGUID::fromString(guidText);
                const fs::path stored(asset.at("path").get<std::string>());
                if (!entry.guid.isValid() || stored.empty()) continue;

                // operator/ keeps an absolute path as it is.
                entry.path = normalizePath((root / stored).lexically_normal().string());
                entry.type = AssetMetadataSerializer::stringToAssetType(asset.value("type", ""));
                entry.importSource = asset.value("importSource", "");
                entry.pluginTypeId = asset.value("pluginTypeId", "");
                ++claims[launch::comparisonKey(fs::path(entry.path))];
                entries.push_back(std::move(entry));
            }

            std::erase_if(entries, [&claims](const AssetDatabaseEntry& entry)
            {
                return claims[launch::comparisonKey(fs::path(entry.path))] > 1;
            });
            return entries;
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Cannot read the asset database index of {}: {}", projectRoot, e.what());
            return {};
        }
    }

    bool AssetDatabase::rebuildFromMetaFiles(const std::string& searchRoot, MetaFileProblems* problems)
    {
        fs::path current = searchRoot;
        try
        {
            std::unique_lock lock(dbMutex);

            guidToEntry.clear();
            pathToGuid.clear();
            dependencies.clear();
            dependents.clear();
            guidsWithoutSavedMeta.clear();
            sharedGuids.clear();
            ++registrationCount;

            // Two copies of one project hold the same GUIDs.
            const std::string root = normalizePath(searchRoot);
            if (keyOf(root) != keyOf(projectRoot)) forgetPaths();
            lastSearchRoot = root;
            projectRoot = root;
            scanComplete = false;

            lock.unlock();

            // Dependency lists collected from v2 metas; applied after all
            // registrations so the graph only contains known assets
            std::vector<std::pair<AssetGUID, std::vector<AssetGUID>>> metaDependencies;

            uint32_t count = 0;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(
                     searchRoot, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator(); ++it)
            {
                const auto& entry = *it;
                if (ec)
                {
                    ec.clear();
                    continue;
                }
                current = entry.path();

                // The editor's own state holds no assets.
                if (entry.is_directory() && launch::isEditorStateDirectory(entry.path()))
                {
                    it.disable_recursion_pending();
                    continue;
                }

                if (!entry.is_regular_file()) continue;

                std::string ext = entry.path().extension().string();
                if (ext != ".vfmeta") continue;

                MetaFileContent content = AssetMetadataSerializer::read(entry.path());
                if (content.state != MetaFileState::Readable)
                {
                    if (problems && content.state != MetaFileState::Missing)
                    {
                        problems->unreadable.push_back(entry.path().string());
                    }
                    continue;
                }
                auto& metadata = content.metadata;

                // Derive asset path by removing .vfmeta extension
                fs::path assetPath = entry.path();
                assetPath = assetPath.parent_path() / assetPath.stem();

                // Left over from an asset that was moved or deleted outside the editor. An error means that nobody can
                // tell, and the asset counts as there.
                std::error_code existsError;
                if (!fs::exists(assetPath, existsError) && !existsError)
                {
                    if (problems)
                    {
                        problems->orphaned.push_back({metadata->guid, normalizePath(assetPath.string()), metadata->type,
                                                      metadata->importSourcePath, metadata->pluginTypeId});
                    }
                    continue;
                }
                if (const auto other = getEntry(metadata->guid); other && problems)
                    problems->displaced.push_back(*other);

                registerAssetWithGUID(metadata->guid, assetPath.string(),
                                      metadata->type, metadata->importSourcePath,
                                      metadata->pluginTypeId);

                if (!metadata->dependencies.empty())
                {
                    metaDependencies.emplace_back(metadata->guid, std::move(metadata->dependencies));
                }
                count++;
            }

            // Seed the dependency graph so Find References works immediately,
            // before (or without) a content scan
            uint32_t seeded = 0;
            for (auto& [guid, deps] : metaDependencies)
            {
                deps.erase(std::remove_if(deps.begin(), deps.end(),
                                          [this](const AssetGUID& dep)
                                          { return !getEntry(dep).has_value(); }),
                           deps.end());
                if (deps.empty()) continue;

                setDependencies(guid, deps);
                seeded++;
            }

            vfLogInfo("Rebuilt asset database from {} meta files ({} with dependencies)", count, seeded);
            lock.lock();
            scanComplete = true;
            for (const auto& [guid, slots] : pathSlots.byGuid)
            {
                if (!guidToEntry.contains(guid)) retirePath(guid);
            }
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to rebuild asset database from meta files: {}", e.what());
            if (problems) problems->failure = "'" + current.string() + "': " + e.what();
            return false;
        }
    }

    bool AssetDatabase::scanWasComplete() const
    {
        std::shared_lock lock(dbMutex);
        return scanComplete;
    }

    std::optional<std::string> AssetDatabase::tryResolveByMetaScan(const AssetGUID& guid)
    {
        {
            std::shared_lock lock(dbMutex);
            if (const auto known = guidToEntry.find(guid); known != guidToEntry.end()) return known->second.path;
            if (scannedAtCount == registrationCount && !unregisteredMetas.contains(guid)) return std::nullopt;
        }

        std::scoped_lock scan(metaScanMutex);
        scanUnregisteredMetas();

        std::unique_lock lock(dbMutex);
        // Another thread found it, or an undo brought the asset back.
        if (const auto known = guidToEntry.find(guid); known != guidToEntry.end()) return known->second.path;

        const auto found = unregisteredMetas.find(guid);
        if (found == unregisteredMetas.end()) return std::nullopt;
        const AssetDatabaseEntry entry = std::move(found->second);
        unregisteredMetas.erase(found);
        std::error_code ec;
        if (!fs::exists(AssetMetadataSerializer::getMetaPath(entry.path), ec)) return std::nullopt; // gone meanwhile

        // Not a reason for another scan, so registrationCount stays.
        pathToGuid[keyOf(entry.path)] = guid;
        showPath(guid, entry.path);
        guidToEntry[guid] = entry;
        vfLogInfo("Resolved missing asset by meta scan: {} -> {}", guid.toString(), entry.path);
        return entry.path;
    }

    void AssetDatabase::scanUnregisteredMetas()
    {
        uint64_t count = 0;
        std::unordered_set<std::string> folders;
        {
            std::shared_lock lock(dbMutex);
            count = registrationCount;
            if (scannedAtCount == count) return;
            if (!lastSearchRoot.empty()) folders.insert(lastSearchRoot);
            for (const auto& [guid, entry] : guidToEntry)
            {
                std::string folder = fs::path(entry.path).parent_path().string();
                if (!folder.empty()) folders.insert(std::move(folder));
            }
        }

        std::unordered_map<AssetGUID, AssetDatabaseEntry, AssetGUID::Hash> found;
        try
        {
            for (const std::string& folder : folders)
            {
                std::error_code ec;
                for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
                     !ec && it != end; it.increment(ec))
                {
                    const fs::path& metaPath = it->path();
                    std::error_code entryError;
                    if (metaPath.extension() != ".vfmeta" || !it->is_regular_file(entryError)) continue;
                    if (auto metadata = AssetMetadataSerializer::load(metaPath))
                    {
                        found.try_emplace(metadata->guid, metadata->guid,
                                          normalizePath((metaPath.parent_path() / metaPath.stem()).string()),
                                          metadata->type, metadata->importSourcePath, metadata->pluginTypeId);
                    }
                }
            }
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Meta scan fallback failed: {}", e.what());
        }

        std::unique_lock lock(dbMutex);
        std::erase_if(found, [this](const auto& meta) { return guidToEntry.contains(meta.first); });
        unregisteredMetas = std::move(found);
        scannedAtCount = count;
    }

    void AssetDatabase::clear()
    {
        std::unique_lock lock(dbMutex);
        guidToEntry.clear();
        pathToGuid.clear();
        dependencies.clear();
        dependents.clear();
        guidsWithoutSavedMeta.clear();
        sharedGuids.clear();
        forgetPaths();
        ++registrationCount;
        lastSearchRoot.clear();
        projectRoot.clear();
        scanComplete = true;
    }
}
