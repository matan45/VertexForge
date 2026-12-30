#include "AssetLifecycleServiceImpl.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "resource/ConvexHullSource.hpp"
#include "resource/ResourceLoadScheduler.hpp"
#include "resource/ResourceManager.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/lifecycle/AssetLifecycleEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../events/project/ResourceEvents.hpp"
#include "../../events/resource/ResourceSchedulerEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/Entity.hpp"
#include "components/Components.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetRef.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <exception>
#include <utility>

namespace services {

	namespace {

		// Only a lookup (invalid when unknown): AssetRef::fromPath would register the file and write a .vfmeta.
		asset::AssetGUID knownGuid(const std::string& path)
		{
			const auto& database = asset::AssetDatabase::instance();
			return database.getGUID(database.resolveAssetPath(path)).value_or(asset::AssetGUID::invalid());
		}

	}

	AssetLifecycleServiceImpl::AssetLifecycleServiceImpl()
	{
		setupReleaseCallback();
	}

	AssetLifecycleServiceImpl::~AssetLifecycleServiceImpl()
	{
		auto& dispatcher = events::EventDispatcher::instance();
		if (sceneClearedSubscription.isValid())
		{
			dispatcher.unsubscribe(sceneClearedSubscription);
		}
		if (entityDeletedSubscription.isValid())
		{
			dispatcher.unsubscribe(entityDeletedSubscription);
		}
		if (sceneLoadedSubscription.isValid())
		{
			dispatcher.unsubscribe(sceneLoadedSubscription);
		}
		if (importCompletedSubscription.isValid())
		{
			dispatcher.unsubscribe(importCompletedSubscription);
		}
	}

	void AssetLifecycleServiceImpl::setupReleaseCallback()
	{
		resource::AssetLifecycleManager::instance().setReleaseCallback(
			[](const asset::AssetGUID& guid, resource::AssetType type)
			{
				events::lifecycle::AssetReleaseReadyNotification notification;
				notification.path = asset::AssetRef::fromGUID(guid).resolve();
				notification.type = type;
				events::EventDispatcher::instance().publish(notification);
			});
	}

	void AssetLifecycleServiceImpl::registerEventHandlers()
	{
		auto& dispatcher = events::EventDispatcher::instance();

		dispatcher.registerCommandHandler<events::lifecycle::ForceReleaseAssetCommand>(
			[](const events::lifecycle::ForceReleaseAssetCommand& cmd)
			{
				if (!resource::AssetLifecycleManager::instance().forceRelease(knownGuid(cmd.path)))
				{
					vfLogWarning("'{}' was not released: it is not loaded, or something still references it", cmd.path);
				}
			});

		dispatcher.registerCommandHandler<events::lifecycle::SetMemoryBudgetCommand>(
			[](const events::lifecycle::SetMemoryBudgetCommand& cmd)
			{
				auto& lifecycle = resource::AssetLifecycleManager::instance();
				auto config = lifecycle.getMemoryBudget();
				config.totalBudgetBytes = cmd.totalBudgetBytes;
				lifecycle.setMemoryBudget(config);
			});

		dispatcher.registerQueryHandler<events::lifecycle::QueryMemoryBudgetQuery>(
			[](const events::lifecycle::QueryMemoryBudgetQuery&)
			{
				auto& lifecycle = resource::AssetLifecycleManager::instance();
				events::lifecycle::MemoryBudgetStatus status;
				status.totalBudgetBytes = lifecycle.getMemoryBudget().totalBudgetBytes;
				status.trackedBytes = lifecycle.getTotalTrackedBytes();
				status.overBudget = lifecycle.isOverBudget();
				return status;
			});

		dispatcher.registerQueryHandler<events::resource::GetResourceSchedulerStatsQuery>(
			[](const events::resource::GetResourceSchedulerStatsQuery&)
			{
				return resource::ResourceLoadScheduler::instance().getStats();
			});

		dispatcher.registerQueryHandler<events::lifecycle::QueryAssetStatsQuery>(
			[](const events::lifecycle::QueryAssetStatsQuery&)
			{
				return resource::AssetLifecycleManager::instance().getAllAssets();
			});

		dispatcher.registerQueryHandler<events::lifecycle::QueryPendingReleasesQuery>(
			[](const events::lifecycle::QueryPendingReleasesQuery&)
			{
				return resource::AssetLifecycleManager::instance().getPendingReleases();
			});

		dispatcher.registerQueryHandler<events::lifecycle::QueryAssetEntryQuery>(
			[](const events::lifecycle::QueryAssetEntryQuery& query)
			{
				return resource::AssetLifecycleManager::instance().getAssetEntry(knownGuid(query.path));
			});

		sceneClearedSubscription = dispatcher.subscribe<events::scene::SceneClearedNotification>(
			[](const events::scene::SceneClearedNotification&)
			{
				resource::ResourceManager::resetLifecycleReferences();
			});

		sceneLoadedSubscription = dispatcher.subscribe<events::scene::SceneLoadedNotification>(
			[this](const events::scene::SceneLoadedNotification&)
			{
				acquireAllEntityAssets();
			});

		entityDeletedSubscription = dispatcher.subscribe<events::scene::EntityDeletedNotification>(
			[](const events::scene::EntityDeletedNotification& notification)
			{
				auto& registry = scene::EntityRegistry::getRegistry();
				auto enttEntity = internal::fromHandle(notification.entity);
				if (!registry.valid(enttEntity)) return;

				auto& lifecycle = resource::AssetLifecycleManager::instance();
				scene::Entity entity(enttEntity);
				resource::releaseEntityAssets(entity, lifecycle);
			});

		// VK-1867: only queue; update() does the work in the AssetLifecycle stage, with no frame task running.
		importCompletedSubscription = dispatcher.subscribe<events::resource::ImportCompletedNotification>(
			[this](const events::resource::ImportCompletedNotification& notification)
			{
				std::scoped_lock lock(reloadMutex);
				for (const auto& result : notification.results)
				{
					const bool reloadable = result.assetType == resource::AssetType::Mesh ||
						result.assetType == resource::AssetType::Animation ||
						result.assetType == resource::AssetType::Texture ||
						result.assetType == resource::AssetType::HDR;
					if (result.success && reloadable && !result.outputPath.empty())
					{
						pendingReloads.push_back({result.outputPath, result.assetType});
					}
				}
			});
	}

	void AssetLifecycleServiceImpl::acquireAllEntityAssets()
	{
		auto& registry = scene::EntityRegistry::getRegistry();
		auto& lifecycle = resource::AssetLifecycleManager::instance();

		auto view = registry.view<components::UUIDComponent>();
		for (auto entity : view)
		{
			scene::Entity sceneEntity(entity);
			resource::acquireEntityAssets(sceneEntity, lifecycle);
		}
	}

	void AssetLifecycleServiceImpl::applyReloads()
	{
		std::vector<ReloadRequest> requests;
		{
			std::scoped_lock lock(reloadMutex);
			requests.swap(pendingReloads);
		}
		if (requests.empty()) return;

		auto& dispatcher = events::EventDispatcher::instance();
		std::vector<std::string> done;
		for (const auto& request : requests)
		{
			// The caches key on the path the asset database gives for the GUID, not on the importer's spelling.
			const auto ref = asset::AssetRef::fromPath(request.path);
			std::string path = ref.resolve();
			if (path.empty())
			{
				path = request.path;
			}
			if (std::find(done.begin(), done.end(), path) != done.end()) continue;
			done.push_back(path);

			const bool isMesh = request.type == resource::AssetType::Mesh;
			switch (request.type)
			{
			case resource::AssetType::Mesh:
				resource::ResourceManager::invalidateMeshCache(ref);
				break;
			case resource::AssetType::Animation:
				resource::ResourceManager::invalidateAnimationCache(ref);
				break;
			case resource::AssetType::Texture:
				resource::ResourceManager::invalidateTextureCache(ref);
				break;
			case resource::AssetType::HDR:
				resource::ResourceManager::invalidateHDRCache(ref);
				break;
			default:
				break;
			}

			events::lifecycle::AssetReloadedNotification notification;
			notification.path = path;
			notification.type = request.type;
			dispatcher.publish(notification);

			if (!isMesh) continue;

			// Logs a .vfCollider whose hulls no longer fit the mesh, also when no body uses the mesh.
			try
			{
				resource::inspectConvexSidecar(path);
			}
			catch (const std::exception& e)
			{
				vfLogWarning("The convex hulls of the reimported mesh '{}' were not checked: {}", path, e.what());
			}

			// After the notification: its physics subscriber drops the cached shapes the rebuild would reuse.
			try
			{
				events::physics::RebuildBodiesUsingMeshCommand rebuild;
				rebuild.meshPath = path;
				dispatcher.execute(rebuild);
			}
			catch (const std::exception& e)
			{
				vfLogWarning("Bodies using the reimported mesh '{}' were not rebuilt: {}", path, e.what());
			}
		}
	}

	void AssetLifecycleServiceImpl::update(float deltaTime)
	{
		applyReloads();
		resource::AssetLifecycleManager::instance().tick(deltaTime);
		// After the releases: the memory they free may let a waiting load start.
		resource::ResourceLoadScheduler::instance().pump();
	}

}
