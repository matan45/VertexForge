#pragma once
#include "AssetTypes.hpp"
#include "../asset/AssetGUID.hpp"
#include <unordered_map>
#include <vector>
#include <mutex>
#include <string>
#include <functional>

namespace resource {

	using ReleaseCallback = std::function<void(const asset::AssetGUID& guid, AssetType type)>;

	// Memory budget enforcement. Assets with refCount > 0 are never evicted —
	// the budget accelerates the existing release pipeline instead: while the
	// tracked total exceeds totalBudgetBytes, pending releases skip their
	// grace period (oldest unreferenced first) and the per-frame release
	// throttle is raised, until the total drops back under budget.
	struct MemoryBudgetConfig
	{
		size_t totalBudgetBytes = 0; // 0 = budget disabled
		uint32_t pressureMaxReleasesPerFrame = 64;
	};

	class AssetLifecycleManager
	{
	public:
		static AssetLifecycleManager& instance();

		AssetLifecycleManager(const AssetLifecycleManager&) = delete;
		AssetLifecycleManager& operator=(const AssetLifecycleManager&) = delete;

		void acquire(const asset::AssetGUID& guid, AssetType type, size_t estimatedMemoryBytes = 0);
		void release(const asset::AssetGUID& guid);
		void tick(float deltaTime);

		void setMemoryBudget(const MemoryBudgetConfig& config);
		MemoryBudgetConfig getMemoryBudget() const;
		size_t getTotalTrackedBytes() const;
		bool isOverBudget() const;

		// Releases an unreferenced asset now instead of after its grace period. False, and nothing happens, when the
		// asset is not tracked or still referenced (VK-1817): its users would keep drawing freed GPU memory, and the
		// reference counts would stay wrong until the scene is reloaded.
		bool forceRelease(const asset::AssetGUID& guid);

		// How long an unreferenced asset waits before tick() releases it.
		float getGracePeriodSeconds() const;

		void addDependency(const asset::AssetGUID& parent, const asset::AssetGUID& child, AssetType childType);
		void removeDependencies(const asset::AssetGUID& parent);

		void setReleaseCallback(ReleaseCallback callback);

		AssetEntry getAssetEntry(const asset::AssetGUID& guid) const;
		std::vector<AssetEntry> getAllAssets() const;
		std::vector<AssetEntry> getPendingReleases() const;

		bool isTracked(const asset::AssetGUID& guid) const;

		void clear();

	private:
		AssetLifecycleManager() = default;
		~AssetLifecycleManager() = default;

		struct DependencyInfo {
			asset::AssetGUID child;
			AssetType childType;
		};

		std::unordered_map<asset::AssetGUID, AssetEntry, asset::AssetGUID::Hash> registry;
		std::vector<asset::AssetGUID> pendingReleaseQueue;
		std::unordered_map<asset::AssetGUID, std::vector<DependencyInfo>, asset::AssetGUID::Hash> dependencies;

		ReleaseCallback releaseCallback;

		float gracePeriodSeconds = 5.0f;
		uint32_t maxReleasesPerFrame = 8;
		MemoryBudgetConfig budgetConfig;

		mutable std::mutex registryMutex;
	};

}
