#pragma once
#include "../EventTypes.hpp"
#include "resource/AssetTypes.hpp"
#include <string>
#include <vector>

// ::resource below: inside events::, a bare "resource" finds events::resource (ResourceEvents.hpp) when that
// header was included first.
namespace events::lifecycle {

	// ============================================================
	// NOTIFICATIONS
	// ============================================================

	struct AssetReleaseReadyNotification : INotification {
		std::string path;
		::resource::AssetType type{};

		std::string_view getName() const override { return "AssetReleaseReady"; }
	};

	// VK-1867, VK-1900: this path has other content now: an import rewrote the asset, or (VK-1970) an asset moved to
	// a path that was in use before. type is Mesh, Animation, Texture or HDR; a subscriber filters on it. Published on
	// the main thread in the AssetLifecycle stage, so
	// subscribers may replace GPU, physics and animation copies at once. The render thread is idle then, but frames
	// already submitted may still run on the GPU: wait for the device before freeing what they use.
	struct AssetReloadedNotification : INotification {
		std::string path;
		::resource::AssetType type{};

		std::string_view getName() const override { return "AssetReloaded"; }
	};

	struct AssetAcquiredNotification : INotification {
		std::string path;
		::resource::AssetType type{};
		uint32_t newRefCount = 0;

		std::string_view getName() const override { return "AssetAcquired"; }
	};

	struct AssetReleasedNotification : INotification {
		std::string path;
		::resource::AssetType type{};
		uint32_t newRefCount = 0;

		std::string_view getName() const override { return "AssetReleased"; }
	};

	// ============================================================
	// COMMANDS
	// ============================================================

	struct ForceReleaseAssetCommand : ::events::ICommand<void> {
		std::string path;

		std::string_view getName() const override { return "ForceReleaseAsset"; }
	};

	struct SetMemoryBudgetCommand : ::events::ICommand<void> {
		size_t totalBudgetBytes = 0; // 0 disables the budget

		std::string_view getName() const override { return "SetMemoryBudget"; }
	};

	// ============================================================
	// QUERIES
	// ============================================================

	struct QueryAssetStatsQuery : ::events::IQuery<std::vector<::resource::AssetEntry>> {
		std::string_view getName() const override { return "QueryAssetStats"; }
	};

	struct QueryPendingReleasesQuery : ::events::IQuery<std::vector<::resource::AssetEntry>> {
		std::string_view getName() const override { return "QueryPendingReleases"; }
	};

	struct QueryAssetEntryQuery : ::events::IQuery<::resource::AssetEntry> {
		std::string path;

		std::string_view getName() const override { return "QueryAssetEntry"; }
	};

	struct MemoryBudgetStatus {
		size_t totalBudgetBytes = 0;
		size_t trackedBytes = 0;
		bool overBudget = false;
	};

	struct QueryMemoryBudgetQuery : ::events::IQuery<MemoryBudgetStatus> {
		std::string_view getName() const override { return "QueryMemoryBudget"; }
	};

}
