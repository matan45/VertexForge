#include "AnimationDataCache.hpp"
#include "resource/ResourceManager.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetRef.hpp"
#include <mutex>
#include <shared_mutex>

namespace animation
{
    namespace
    {
        // Drops the entries whose key path resolves to `guid` and returns them. Call it with the cache locked.
        template <typename T>
        std::vector<std::shared_ptr<T>> dropEntriesOf(std::unordered_map<std::string, std::shared_ptr<T>>& cache,
                                                      const asset::AssetGUID& guid)
        {
            // AssetDatabase::getGUID is a pure lookup. AssetRef::fromPath would auto-register a key
            // the database no longer knows (writing a .vfmeta) while the cache lock is held.
            auto& database = asset::AssetDatabase::instance();
            std::vector<std::shared_ptr<T>> dropped;
            for (auto it = cache.begin(); it != cache.end();)
            {
                const auto keyGuid = database.getGUID(database.resolveAssetPath(it->first));
                if (keyGuid && *keyGuid == guid)
                {
                    dropped.push_back(std::move(it->second));
                    it = cache.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            return dropped;
        }
    }

    std::shared_ptr<animator::AnimatorData> AnimationDataCache::loadAnimatorData(const std::string& path)
    {
        if (path.empty())
        {
            return nullptr;
        }

        {
            std::shared_lock readLock(cacheMutex);
            auto it = animatorDataCache.find(path);
            if (it != animatorDataCache.end())
            {
                return it->second;
            }
        }

        // Load outside the lock so concurrent cold loads of different assets don't serialize
        // (and so a blocking resource load never holds the cache lock).
        auto data = resource::ResourceManager::loadAnimator(asset::AssetRef::fromPath(path));
        if (!data)
        {
            vfLogError("[AnimationDataCache] Failed to load animator: {}", path);
            return nullptr;
        }

        // First-writer-wins: if another worker inserted meanwhile, drop our copy and return theirs.
        std::unique_lock writeLock(cacheMutex);
        auto [it, inserted] = animatorDataCache.try_emplace(path, std::move(data));
        return it->second;
    }

    const resource::AnimationData* AnimationDataCache::loadAnimation(const std::string& path)
    {
        if (path.empty())
        {
            return nullptr;
        }

        {
            std::shared_lock readLock(cacheMutex);
            auto it = animationDataCache.find(path);
            if (it != animationDataCache.end())
            {
                return it->second.get();
            }
        }

        // Load outside the lock (loadAnimationAsync().get() blocks) so the cache lock is never
        // held across a load and concurrent cold loads don't serialize.
        auto future = resource::ResourceManager::loadAnimationAsync(asset::AssetRef::fromPath(path),
            resource::LoadHint{.importance = resource::LoadImportance::Critical}); // this thread waits for it
        auto animData = future.get();

        if (!animData)
        {
            vfLogError("[AnimationDataCache] Failed to load animation: {}", path);
            return nullptr;
        }

        // First-writer-wins: re-check under the write lock; another worker may have inserted it.
        std::unique_lock writeLock(cacheMutex);
        auto [it, inserted] = animationDataCache.try_emplace(path, std::move(animData));
        return it->second.get();
    }

    const resource::SkeletonData* AnimationDataCache::loadSkeleton(const std::string& meshPath)
    {
        if (meshPath.empty())
        {
            return nullptr;
        }

        {
            // Key-presence is the hit test: a present nullptr is the negative cache for a mesh
            // with no skeleton, exactly as below.
            std::shared_lock readLock(cacheMutex);
            auto it = skeletonDataCache.find(meshPath);
            if (it != skeletonDataCache.end())
            {
                return it->second.get();
            }
        }

        // Read the skeleton outside the lock.
        auto stream = resource::MeshStreamResource::openStream(meshPath);
        if (!stream)
        {
            // Transient open failure: do not cache (matches original behavior).
            vfLogError("[AnimationDataCache] Failed to open mesh for skeleton: {}", meshPath);
            return nullptr;
        }

        if (!stream->hasSkeletonData())
        {
            vfLogWarning("[AnimationDataCache] Mesh has no skeleton data: {}", meshPath);
            std::unique_lock writeLock(cacheMutex);
            auto [it, inserted] = skeletonDataCache.try_emplace(meshPath, nullptr);
            return it->second.get();
        }

        auto skeletonData = std::make_shared<resource::SkeletonData>();
        if (!stream->readSkeleton(*skeletonData))
        {
            vfLogError("[AnimationDataCache] Failed to read skeleton from: {}", meshPath);
            std::unique_lock writeLock(cacheMutex);
            auto [it, inserted] = skeletonDataCache.try_emplace(meshPath, nullptr);
            return it->second.get();
        }

        // First-writer-wins: a real skeleton inserted by another worker is kept over ours.
        std::unique_lock writeLock(cacheMutex);
        auto [it, inserted] = skeletonDataCache.try_emplace(meshPath, std::move(skeletonData));
        return it->second.get();
    }

    const std::vector<animator::SocketDefinition>* AnimationDataCache::loadSockets(const std::string& meshPath)
    {
        // Skinned mesh: skeleton.sockets is authoritative (return it whether empty or not).
        // loadSkeleton returns a present-nullptr for static meshes, so a null result here
        // means "not skinned" and we fall through to the static SOK2 path.
        const resource::SkeletonData* skeleton = loadSkeleton(meshPath);
        if (skeleton)
        {
            return &skeleton->sockets;
        }
        return loadStaticSockets(meshPath);
    }

    const std::vector<animator::SocketDefinition>* AnimationDataCache::loadStaticSockets(const std::string& meshPath)
    {
        if (meshPath.empty())
        {
            return nullptr;
        }

        {
            // Present-key is the hit test; a present nullptr is the negative cache.
            std::shared_lock readLock(cacheMutex);
            auto it = staticSocketCache.find(meshPath);
            if (it != staticSocketCache.end())
            {
                return it->second.get();
            }
        }

        // Read the SOK2 block outside the lock.
        auto stream = resource::MeshStreamResource::openStream(meshPath);
        if (!stream)
        {
            // Transient open failure: do not cache.
            vfLogError("[AnimationDataCache] Failed to open mesh for static sockets: {}", meshPath);
            return nullptr;
        }

        if (!stream->hasSocketData())
        {
            std::unique_lock writeLock(cacheMutex);
            auto [it, inserted] = staticSocketCache.try_emplace(meshPath, nullptr);
            return it->second.get();
        }

        resource::SkeletonData tmp; // no bones -> socket.boneIndex resolves to -1 (static)
        if (!stream->readSockets(tmp))
        {
            vfLogError("[AnimationDataCache] Failed to read static sockets from: {}", meshPath);
            std::unique_lock writeLock(cacheMutex);
            auto [it, inserted] = staticSocketCache.try_emplace(meshPath, nullptr);
            return it->second.get();
        }

        auto sockets = std::make_shared<std::vector<animator::SocketDefinition>>(std::move(tmp.sockets));

        // First-writer-wins.
        std::unique_lock writeLock(cacheMutex);
        auto [it, inserted] = staticSocketCache.try_emplace(meshPath, std::move(sockets));
        return it->second.get();
    }

    void AnimationDataCache::invalidateSkeleton(const std::string& meshPath)
    {
        std::unique_lock writeLock(cacheMutex);
        skeletonDataCache.erase(meshPath);
        staticSocketCache.erase(meshPath);
    }

    bool AnimationDataCache::hasMeshEntry(const std::string& meshPath) const
    {
        std::shared_lock readLock(cacheMutex);
        return skeletonDataCache.contains(meshPath) || staticSocketCache.contains(meshPath);
    }

    std::vector<std::shared_ptr<animator::AnimatorData>> AnimationDataCache::invalidateAnimatorData(const asset::AssetGUID& guid)
    {
        if (!guid.isValid())
            return {};

        std::unique_lock writeLock(cacheMutex);
        return dropEntriesOf(animatorDataCache, guid);
    }

    std::vector<std::shared_ptr<resource::AnimationData>> AnimationDataCache::invalidateAnimation(const asset::AssetGUID& guid)
    {
        if (!guid.isValid())
            return {};

        std::unique_lock writeLock(cacheMutex);
        return dropEntriesOf(animationDataCache, guid);
    }

    void AnimationDataCache::clearAll()
    {
        std::unique_lock writeLock(cacheMutex);
        animatorDataCache.clear();
        animationDataCache.clear();
        skeletonDataCache.clear();
        staticSocketCache.clear();
    }
}
