#pragma once
#include "../../interfaces/lifecycle/IAssetLifecycleService.hpp"
#include "../../events/EventTypes.hpp"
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

		void acquireAllEntityAssets();

		// VK-1867: announces the queued reimports, on the main thread.
		void applyReloads();

		struct ReloadRequest {
			std::string path;
			resource::AssetType type{};
		};
		std::mutex reloadMutex; // imports complete on their own thread
		std::vector<ReloadRequest> pendingReloads;

		::events::SubscriptionToken sceneClearedSubscription;
		::events::SubscriptionToken entityDeletedSubscription;
		::events::SubscriptionToken sceneLoadedSubscription;
		::events::SubscriptionToken importCompletedSubscription;
	};

}
