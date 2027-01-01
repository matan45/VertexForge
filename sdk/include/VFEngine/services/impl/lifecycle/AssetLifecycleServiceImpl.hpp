#pragma once
#include "../../interfaces/lifecycle/IAssetLifecycleService.hpp"
#include "../../events/EventTypes.hpp"
#include "asset/PathMove.hpp"
#include "resource/AssetTypes.hpp"
#include <mutex>
#include <string>
#include <vector>

namespace services {

	class AssetLifecycleServiceImpl : public IAssetLifecycleService {
	public:
		AssetLifecycleServiceImpl();
		~AssetLifecycleServiceImpl() override;

		void registerEventHandlers() override;
		void update(float deltaTime) override;

	private:
		void setupReleaseCallback();

		// Counts the assets of the scene's entities, or of those in an open prefab or UI layer. A cleared scene takes
		// the counts of both, but only the entities of the scene.
		void acquireEntityAssets(bool inEditorSandbox);

		// VK-1970: everything that is loaded follows what file operations moved, on the main thread.
		void applyMoves();
		void reloadReusedPaths(const std::vector<asset::AssetPathChange>& changes);
		void releaseFormerPaths();

		// VK-1867: announces the queued reimports, on the main thread.
		void applyReloads();

		struct ReloadRequest {
			std::string path;
			resource::AssetType type{};
		};
		// A FilesMovedNotification or, when scanned, the ReferencesUpdatedNotification of the same operation.
		struct MoveStep {
			std::vector<asset::PathMove> moves;
			std::vector<std::string> rewrittenFiles;
			bool scanned = false;
		};

		std::mutex queueMutex; // imports and file operations complete on their own thread
		std::vector<ReloadRequest> pendingReloads;
		std::vector<MoveStep> pendingMoves; // in their order: a move and its undo are not one move
		bool fileBatchRuns = false;

		// Only on the main thread. A loaded material names its textures by path, so what is loaded under the old path
		// of an asset stays until the material files are rewritten and read again.
		std::vector<asset::AssetPathChange> formerPaths;
		int runningScans = 0;

		::events::SubscriptionToken sceneClearedSubscription;
		::events::SubscriptionToken entityDeletedSubscription;
		::events::SubscriptionToken sceneLoadedSubscription;
		::events::SubscriptionToken importCompletedSubscription;
		::events::SubscriptionToken filesMovedSubscription;
		::events::SubscriptionToken referencesUpdatedSubscription;
		::events::SubscriptionToken fileBatchStartedSubscription;
		::events::SubscriptionToken fileBatchCompletedSubscription;
	};

}
