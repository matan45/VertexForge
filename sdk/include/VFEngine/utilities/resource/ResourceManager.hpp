#pragma once
#include <memory>
#include "../print/Log.hpp"
#include "../asset/AssetRef.hpp"
#include <unordered_map>
#include <string>
#include <future>
#include <mutex>
#include <optional>
#include <chrono>
#include <thread>

#include <filesystem>
namespace fs = std::filesystem;

#include "../material/MaterialTypes.hpp"
#include "../material/MaterialInstanceTypes.hpp"
#include "../animator/AnimatorTypes.hpp"
#include "../terrain/TerrainMaterialTypes.hpp"
#include "../retargeting/RetargetTypes.hpp"
#include "Types.hpp"
#include "ShaderResource.hpp"
#include "MeshStreamHandle.hpp"
#include "AssetLifecycleManager.hpp"
#include "ResourceLoadTypes.hpp"
#include "CancellationToken.hpp"
#include "ResourceLoadScheduler.hpp"
#include "ResourceLoadEstimate.hpp"
#include "PendingLoads.hpp"

namespace resource {
	class ResourceManager
	{
	private:
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<TextureData>, asset::AssetGUID::Hash> textureCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<HDRData>, asset::AssetGUID::Hash> hdrCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<AudioData>, asset::AssetGUID::Hash> audioCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<MeshesData>, asset::AssetGUID::Hash> meshCache;
		inline static std::unordered_map<std::string, std::weak_ptr<std::vector<ShaderModel>>> shaderCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<material::MaterialData>, asset::AssetGUID::Hash> materialCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<material::MaterialInstanceData>, asset::AssetGUID::Hash> materialInstanceCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<FontData>, asset::AssetGUID::Hash> fontCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<AnimationData>, asset::AssetGUID::Hash> animationCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<animator::AnimatorData>, asset::AssetGUID::Hash> animatorCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<terrain::TerrainMaterialData>, asset::AssetGUID::Hash> terrainMaterialCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<retargeting::HumanoidRigData>, asset::AssetGUID::Hash> humanoidRigCache;
		inline static std::unordered_map<asset::AssetGUID, std::weak_ptr<retargeting::RetargetMapData>, asset::AssetGUID::Hash> retargetMapCache;

		// In-flight async loads: a second caller for the same resource joins the load instead of starting another.
		inline static PendingLoadMap<asset::AssetGUID, TextureData, asset::AssetGUID::Hash> pendingTextureLoads;
		inline static PendingLoadMap<asset::AssetGUID, HDRData, asset::AssetGUID::Hash> pendingHDRLoads;
		inline static PendingLoadMap<asset::AssetGUID, AudioData, asset::AssetGUID::Hash> pendingAudioLoads;
		inline static PendingLoadMap<asset::AssetGUID, MeshesData, asset::AssetGUID::Hash> pendingMeshLoads;
		inline static PendingLoadMap<asset::AssetGUID, FontData, asset::AssetGUID::Hash> pendingFontLoads;
		inline static PendingLoadMap<asset::AssetGUID, AnimationData, asset::AssetGUID::Hash> pendingAnimationLoads;
		inline static PendingLoadMap<std::string, std::vector<ShaderModel>> pendingShaderLoads;

		// Never call the scheduler and never answer a load's callers while holding it: the scheduler's mutex comes first.
		inline static std::mutex cacheMutex;
		inline static std::jthread cleanupThread;
		inline static std::condition_variable cleanupCondition;
		inline static std::atomic<bool> running;
		inline static std::atomic<bool> shuttingDown{ false };
		inline static std::atomic<int32_t> pendingAsyncOps{ 0 }; // loads whose callers have no answer yet

	public:
		static FileType readHeaderFile(const fs::path& filePath);

		// Asset-based loading (GUID-keyed)
		static std::future<std::shared_ptr<TextureData>> loadTextureAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);
		static std::future<std::shared_ptr<HDRData>> loadHDRAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);
		static std::future<std::shared_ptr<AudioData>> loadAudioAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);
		static std::future<std::shared_ptr<MeshesData>> loadMeshAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);
		static std::future<std::shared_ptr<FontData>> loadFontAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);
		static std::future<std::shared_ptr<AnimationData>> loadAnimationAsync(const asset::AssetRef& ref, const LoadHint& hint = {}, CancellationToken::Ptr cancellation = nullptr);

		// Shader loading (path-based, internal engine resources)
		static std::future<std::shared_ptr<std::vector<ShaderModel>>> loadShaderAsync(std::string_view path);

		// Synchronous asset loading
		static std::shared_ptr<material::MaterialData> loadMaterial(const asset::AssetRef& ref);
		static std::shared_ptr<material::MaterialInstanceData> loadMaterialInstance(const asset::AssetRef& ref);
		static std::shared_ptr<animator::AnimatorData> loadAnimator(const asset::AssetRef& ref);
		static std::shared_ptr<terrain::TerrainMaterialData> loadTerrainMaterial(const asset::AssetRef& ref);
		static std::shared_ptr<retargeting::HumanoidRigData> loadHumanoidRig(const asset::AssetRef& ref);
		static std::shared_ptr<retargeting::RetargetMapData> loadRetargetMap(const asset::AssetRef& ref);

		// Invalidate cache entries (for reload support)
		static void invalidateMaterialCache(const asset::AssetRef& ref);
		static void invalidateMaterialInstanceCache(const asset::AssetRef& ref);
		static void invalidateTerrainMaterialCache(const asset::AssetRef& ref);
		// VK-1629: reimporting a .vfFont rewrites the file under an unchanged GUID,
		// so the cached FontData has to be dropped or every reader keeps the old
		// atlas. Only drops this manager's entry — a graphics-side TextFontCache
		// entry already handed out is unaffected.
		static void invalidateFontCache(const asset::AssetRef& ref);
		// VK-1656: a saved .vfAnimator keeps its GUID, so its entry must go for the next
		// loadAnimator to read the new file. The cache is per binary: only the calling
		// module's entry is dropped (RuntimeAnimatorSystem calls it inside Animation.dll).
		static void invalidateAnimatorCache(const asset::AssetRef& ref);
		// VK-1867, VK-1900: a reimport rewrites the asset file under its old GUID. Per binary too, and data
		// already handed out stays alive with its owners. A load still in flight does not enter the cache.
		static void invalidateMeshCache(const asset::AssetRef& ref);
		static void invalidateAnimationCache(const asset::AssetRef& ref);
		static void invalidateTextureCache(const asset::AssetRef& ref);
		static void invalidateHDRCache(const asset::AssetRef& ref);

		// A new scene counts its references from zero, but what the caches still hold keeps its own: it is given back
		// when the data goes, and must not be taken from an entity of the new scene.
		static void resetLifecycleReferences();

		static void init();
		static void cleanUp();

	private:
		static void periodicCleanup();
		static void unloadUnusedResources();
		static void notifyThread();
		static void releaseResources();

		template <typename T>
		static void dropRewritten(
			const asset::AssetRef& ref,
			std::unordered_map<asset::AssetGUID, std::weak_ptr<T>, asset::AssetGUID::Hash>& cache,
			PendingLoadMap<asset::AssetGUID, T, asset::AssetGUID::Hash>& pendingLoads);

		template <typename T, typename LoaderFunc, typename MemoryEstimator = std::nullptr_t>
		static std::future<std::shared_ptr<T>> loadResourceAsync(
			const asset::AssetRef& ref,
			std::unordered_map<asset::AssetGUID, std::weak_ptr<T>, asset::AssetGUID::Hash>& cache,
			PendingLoadMap<asset::AssetGUID, T, asset::AssetGUID::Hash>& pendingLoads,
			LoaderFunc loader,
			AssetType assetType = AssetType::COUNT,
			MemoryEstimator memEstimator = nullptr,
			const LoadHint& hint = {},
			CancellationToken::Ptr cancellation = nullptr);

		// The data from the cache, or a place in the load in flight. Empty: the caller has to start a load. Caller
		// holds cacheMutex, and passes raiseId to raiseLoad() once it let go of it.
		template <typename Key, typename T, typename Hash>
		static std::optional<std::future<std::shared_ptr<T>>> findOrJoin(
			const Key& key,
			const std::unordered_map<Key, std::weak_ptr<T>, Hash>& cache,
			const PendingLoadMap<Key, T, Hash>& pendingLoads,
			LoadImportance importance,
			uint64_t& raiseId);

		// 0 = nothing to raise. Never with cacheMutex held: the load may run right here, and it takes that mutex.
		static void raiseLoad(uint64_t requestId, LoadImportance importance);

		// load() reads the data on a worker thread, store(data, progress) puts it into the cache under cacheMutex.
		template <typename Key, typename T, typename Hash, typename LoadFunc, typename StoreFunc>
		static std::future<std::shared_ptr<T>> startOrJoin(
			const Key& key,
			std::string name,
			std::unordered_map<Key, std::weak_ptr<T>, Hash>& cache,
			PendingLoadMap<Key, T, Hash>& pendingLoads,
			LoadRequest request,
			CancellationToken::Ptr caller,
			LoadFunc load,
			StoreFunc store);

		template <typename T>
		static std::future<T> make_ready_future(T value) {
			std::promise<T> promise;
			promise.set_value(std::move(value));
			return promise.get_future();
		}
	};

	template <typename Key, typename T, typename Hash>
	inline std::optional<std::future<std::shared_ptr<T>>> ResourceManager::findOrJoin(
		const Key& key,
		const std::unordered_map<Key, std::weak_ptr<T>, Hash>& cache,
		const PendingLoadMap<Key, T, Hash>& pendingLoads,
		LoadImportance importance,
		uint64_t& raiseId)
	{
		if (const auto cached = cache.find(key); cached != cache.end()) {
			if (auto resource = cached->second.lock())
				return make_ready_future(std::move(resource));
		}

		const auto it = pendingLoads.find(key);
		if (it == pendingLoads.end())
			return std::nullopt;

		PendingLoad<T>& pending = *it->second;
		if (importance < pending.importance) { // Critical is 0
			pending.importance = importance;
			raiseId = pending.requestId;
		}
		return pending.addCaller();
	}

	template <typename Key, typename T, typename Hash, typename LoadFunc, typename StoreFunc>
	inline std::future<std::shared_ptr<T>> ResourceManager::startOrJoin(
		const Key& key,
		std::string name,
		std::unordered_map<Key, std::weak_ptr<T>, Hash>& cache,
		PendingLoadMap<Key, T, Hash>& pendingLoads,
		LoadRequest request,
		CancellationToken::Ptr caller,
		LoadFunc load,
		StoreFunc store)
	{
		const LoadImportance importance = request.hint.importance;
		// The load's own token: the scheduler cancels it when it drops the load, and the first caller's token must not
		// end a load that others have joined.
		const auto token = CancellationToken::create();
		request.cancellation = token;
		request.progress = LoadProgress::create();
		request.computedPriority = ResourceLoadScheduler::computePriority(request.hint, {0.0f, 0.0f, 0.0f});

		const auto pending = std::make_shared<PendingLoad<T>>();
		pending->importance = importance;
		auto result = pending->addCaller();
		auto delivery = std::make_shared<LoadDelivery<Key, T, Hash>>(
			pendingLoads, key, pending, cacheMutex, pendingAsyncOps);

		uint64_t raiseId = 0;
		std::optional<std::future<std::shared_ptr<T>>> joined;
		{
			std::scoped_lock lock(cacheMutex);
			// Once more: another thread may have started this load since the caller looked.
			joined = findOrJoin(key, cache, pendingLoads, importance, raiseId);
			if (!joined)
				pendingLoads[key] = pending;
		}
		if (joined) {
			raiseLoad(raiseId, importance);
			return std::move(*joined);
		}

		request.executeLoad = [delivery = std::move(delivery), token, caller = std::move(caller),
			progress = request.progress, name = std::move(name), load = std::move(load), store = std::move(store)]() {
			bool wanted = false;
			{
				std::scoped_lock lock(cacheMutex);
				// A caller that cancels gives up only its own wait. Decided and closed under one lock, so nobody can
				// join in between.
				const bool givenUp = caller && caller->isCancelled() && !delivery->isShared();
				wanted = !givenUp && !token->isCancelled() && !shuttingDown.load(std::memory_order_acquire);
				if (!wanted)
					delivery->close();
			}
			if (!wanted) {
				token->cancel(); // the scheduler records the load as cancelled
				progress->setStage(LoadStage::Cancelled);
				delivery->deliver(nullptr);
				return;
			}

			std::shared_ptr<T> resource;
			try {
				resource = std::make_shared<T>(load());
				std::scoped_lock lock(cacheMutex);
				if (delivery->close() && !shuttingDown.load(std::memory_order_acquire))
					store(resource, *progress);
			}
			catch (const std::exception& e) {
				progress->setStage(LoadStage::Failed);
				vfLogError("Exception loading resource '{}': {}", name, e.what());
				resource = nullptr;
			}
			catch (...) {
				progress->setStage(LoadStage::Failed);
				vfLogError("Unknown exception loading resource '{}'", name);
				resource = nullptr;
			}
			delivery->deliver(std::move(resource));
		};

		const uint64_t requestId = ResourceLoadScheduler::instance().submit(std::move(request));
		LoadImportance strongest = importance;
		{
			std::scoped_lock lock(cacheMutex);
			pending->requestId = requestId;
			strongest = pending->importance;
		}
		// Somebody joined before the id was known, and could not raise the load.
		if (strongest < importance)
			raiseLoad(requestId, strongest);
		return result;
	}

	template<typename T, typename LoaderFunc, typename MemoryEstimator>
	inline std::future<std::shared_ptr<T>> ResourceManager::loadResourceAsync(
		const asset::AssetRef& ref,
		std::unordered_map<asset::AssetGUID, std::weak_ptr<T>, asset::AssetGUID::Hash>& cache,
		PendingLoadMap<asset::AssetGUID, T, asset::AssetGUID::Hash>& pendingLoads,
		LoaderFunc loader, AssetType assetType, MemoryEstimator memEstimator,
		const LoadHint& hint, CancellationToken::Ptr cancellation)
	{
		auto guid = ref.getGUID();
		if (!guid.isValid()) {
			vfLogError("Invalid AssetRef provided for resource loading");
			return make_ready_future(std::shared_ptr<T>(nullptr));
		}

		// Before resolve(), which may have to search the disk
		uint64_t raiseId = 0;
		std::optional<std::future<std::shared_ptr<T>>> joined;
		{
			std::scoped_lock lock(cacheMutex);
			joined = findOrJoin(guid, cache, pendingLoads, hint.importance, raiseId);
		}
		if (joined) {
			raiseLoad(raiseId, hint.importance);
			return std::move(*joined);
		}

		std::string path = ref.resolve();
		if (path.empty()) {
			vfLogError("Failed to resolve AssetRef GUID: {}", guid.toString());
			return make_ready_future(std::shared_ptr<T>(nullptr));
		}

		LoadRequest request;
		request.guid = guid;
		request.hint = hint;
		// VK-1434: tag the request for the CPU pre-load memory gate. The estimate is throttle-only —
		// the real decoded size is recorded by AssetLifecycleManager after decode.
		request.assetType = assetType;
		request.estimatedBytes = estimatePreDecodeBytes(assetType, path);

		return startOrJoin(guid, path, cache, pendingLoads, std::move(request), std::move(cancellation),
			[loader, path]() { return loader(path); },
			[guid, assetType, memEstimator, &cache](const std::shared_ptr<T>& resource, LoadProgress& progress) {
				const bool replacesExpired = cache.contains(guid);
				cache[guid] = resource;
				if (assetType == AssetType::COUNT) return;
				// The entry had not been cleaned up yet, and one entry holds one reference.
				if (replacesExpired) AssetLifecycleManager::instance().release(guid);
				size_t memBytes = 0;
				if constexpr (!std::is_null_pointer_v<MemoryEstimator>) {
					memBytes = memEstimator(*resource);
				}
				progress.setBytes(memBytes);
				AssetLifecycleManager::instance().acquire(guid, assetType, memBytes);
			});
	}
}
