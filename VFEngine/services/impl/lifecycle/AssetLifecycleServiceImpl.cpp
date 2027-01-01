#include "AssetLifecycleServiceImpl.hpp"
#include "LivePathRemap.hpp"
#include "../common/ProjectPaths.hpp"
#include "material/MaterialManager.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "resource/ConvexHullSource.hpp"
#include "resource/ResourceLoadScheduler.hpp"
#include "resource/ResourceManager.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/asset/AssetDatabaseEvents.hpp"
#include "../../events/lifecycle/AssetLifecycleEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../events/project/FileOperationsEvents.hpp"
#include "../../events/project/ResourceEvents.hpp"
#include "../../events/render/MaterialEvents.hpp"
#include "../../events/resource/ResourceSchedulerEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EditorSandbox.hpp"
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
			const std::string resolved = database.resolveAssetPath(path);
			const auto known = database.getGUID(resolved);
			return known ? *known : database.getMovedGUID(resolved).value_or(asset::AssetGUID::invalid());
		}

		// The types with an AssetReloadedNotification.
		bool isReloadable(resource::AssetType type)
		{
			return type == resource::AssetType::Mesh || type == resource::AssetType::Animation ||
				type == resource::AssetType::Texture || type == resource::AssetType::HDR;
		}

		void releasePath(const std::string& path, resource::AssetType type)
		{
			events::lifecycle::AssetReleaseReadyNotification notification;
			notification.path = path;
			notification.type = type;
			events::EventDispatcher::instance().publish(notification);
		}

		// What an editor does after it wrote the file. Loaded data that holds references needs nothing, but a material
		// and an effect keep paths.
		void announceRewrite(const std::string& file)
		{
			auto& dispatcher = events::EventDispatcher::instance();
			std::string path = asset::AssetRef::fromGUID(knownGuid(file)).resolve();
			if (path.empty())
			{
				path = file;
			}

			if (material::isMaterialFile(path) || material::isInstanceFile(path))
			{
				material::MaterialManager::instance().fileChanged(path);
				events::material::MaterialFileSavedNotification saved;
				saved.materialPath = path;
				dispatcher.publish(saved);
			}
			events::resource::AssetSavedNotification saved;
			saved.filePath = path;
			dispatcher.publish(saved);
		}

	}

	AssetLifecycleServiceImpl::AssetLifecycleServiceImpl()
	{
		setupReleaseCallback();
	}

	AssetLifecycleServiceImpl::~AssetLifecycleServiceImpl()
	{
		auto& dispatcher = events::EventDispatcher::instance();
		for (auto* subscription : {&sceneClearedSubscription, &entityDeletedSubscription, &sceneLoadedSubscription,
		                           &importCompletedSubscription, &filesMovedSubscription,
		                           &referencesUpdatedSubscription, &fileBatchStartedSubscription,
		                           &fileBatchCompletedSubscription})
		{
			if (subscription->isValid())
			{
				dispatcher.unsubscribe(*subscription);
			}
		}
		dispatcher.unregisterQueryHandler<events::fileops::IsFileOperationPendingQuery>();
	}

	void AssetLifecycleServiceImpl::setupReleaseCallback()
	{
		resource::AssetLifecycleManager::instance().setReleaseCallback(
			[](const asset::AssetGUID& guid, resource::AssetType type)
			{
				releasePath(asset::AssetRef::fromGUID(guid).resolve(), type);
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
			[this](const events::scene::SceneClearedNotification&)
			{
				resource::ResourceManager::resetLifecycleReferences();
				acquireEntityAssets(true); // an open prefab is still there
			});

		sceneLoadedSubscription = dispatcher.subscribe<events::scene::SceneLoadedNotification>(
			[this](const events::scene::SceneLoadedNotification&)
			{
				acquireEntityAssets(false);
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
				std::scoped_lock lock(queueMutex);
				for (const auto& result : notification.results)
				{
					if (result.success && isReloadable(result.assetType) && !result.outputPath.empty())
					{
						pendingReloads.push_back({result.outputPath, result.assetType});
					}
				}
			});

		filesMovedSubscription = dispatcher.subscribe<events::fileops::FilesMovedNotification>(
			[this](const events::fileops::FilesMovedNotification& notification)
			{
				std::scoped_lock lock(queueMutex);
				pendingMoves.push_back({notification.moves, {}, false});
			});

		referencesUpdatedSubscription = dispatcher.subscribe<events::fileops::ReferencesUpdatedNotification>(
			[this](const events::fileops::ReferencesUpdatedNotification& notification)
			{
				std::scoped_lock lock(queueMutex);
				pendingMoves.push_back({notification.moves, notification.files, true});
			});

		fileBatchStartedSubscription = dispatcher.subscribe<events::fileops::FileOpBatchStartedNotification>(
			[this](const events::fileops::FileOpBatchStartedNotification&)
			{
				std::scoped_lock lock(queueMutex);
				fileBatchRuns = true;
			});

		fileBatchCompletedSubscription = dispatcher.subscribe<events::fileops::FileOpBatchCompletedNotification>(
			[this](const events::fileops::FileOpBatchCompletedNotification&)
			{
				std::scoped_lock lock(queueMutex);
				fileBatchRuns = false;
			});

		dispatcher.registerQueryHandler<events::fileops::IsFileOperationPendingQuery>(
			[this](const events::fileops::IsFileOperationPendingQuery&)
			{
				std::scoped_lock lock(queueMutex);
				return fileBatchRuns || !pendingMoves.empty();
			});
	}

	void AssetLifecycleServiceImpl::acquireEntityAssets(bool inEditorSandbox)
	{
		auto& registry = scene::EntityRegistry::getRegistry();
		auto& lifecycle = resource::AssetLifecycleManager::instance();

		auto view = registry.view<components::UUIDComponent>();
		for (auto entity : view)
		{
			if (scene::isInEditorSandbox(registry, entity) != inEditorSandbox) continue;
			scene::Entity sceneEntity(entity);
			resource::acquireEntityAssets(sceneEntity, lifecycle);
		}
	}

	void AssetLifecycleServiceImpl::applyMoves()
	{
		std::vector<MoveStep> steps;
		{
			std::scoped_lock lock(queueMutex);
			steps.swap(pendingMoves);
		}
		const auto changes = asset::AssetDatabase::instance().publishPathChanges();
		if (steps.empty() && changes.empty()) return;

		const auto scansEnded = static_cast<int>(std::ranges::count(steps, true, &MoveStep::scanned));
		int movesLeft = static_cast<int>(steps.size()) - scansEnded;
		runningScans += movesLeft - scansEnded;
		if (movesLeft == 0 && !changes.empty())
		{
			steps.insert(steps.begin(), MoveStep{}); // a new scan of the project found assets elsewhere
			movesLeft = 1;
		}

		const std::vector<std::string> folders{projectWorkingDirectory(), projectScriptsFolder()};
		for (MoveStep& step : steps)
		{
			const asset::PathMoveMap moved(step.moves);
			// Once more after the scan: a scene may have been loaded before its file got the new paths.
			remapComponentPaths(scene::EntityRegistry::getRegistry(), moved, folders);
			if (step.scanned) continue;

			material::MaterialManager::instance().filesMoved(moved);
			events::assetdb::AssetPathsChangedNotification notification;
			notification.moves = std::move(step.moves);
			if (--movesLeft == 0)
			{
				notification.assets = changes;
			}
			events::EventDispatcher::instance().publish(notification);
		}
		reloadReusedPaths(changes);
		formerPaths.insert(formerPaths.end(), changes.begin(), changes.end());

		for (const MoveStep& step : steps)
		{
			for (const std::string& file : step.rewrittenFiles)
			{
				announceRewrite(file);
			}
		}
		if (runningScans == 0)
		{
			releaseFormerPaths();
		}
	}

	void AssetLifecycleServiceImpl::reloadReusedPaths(const std::vector<asset::AssetPathChange>& changes)
	{
		for (const asset::AssetPathChange& change : changes)
		{
			if (!change.newPathWasShown) continue;

			// What is loaded from there may be another asset, or this one before it was changed elsewhere.
			if (isReloadable(change.type))
			{
				std::scoped_lock lock(queueMutex);
				pendingReloads.push_back({change.newPath, change.type});
			}
			else if (change.type == resource::AssetType::Audio)
			{
				releasePath(change.newPath, change.type);
			}
			else
			{
				announceRewrite(change.newPath);
			}
		}
	}

	void AssetLifecycleServiceImpl::releaseFormerPaths()
	{
		const auto& database = asset::AssetDatabase::instance();
		for (const asset::AssetPathChange& change : std::exchange(formerPaths, {}))
		{
			// Not when another asset is there now: it may be on the screen.
			if (!database.getGUID(change.oldPath))
			{
				releasePath(change.oldPath, change.type);
			}
		}
	}

	void AssetLifecycleServiceImpl::applyReloads()
	{
		std::vector<ReloadRequest> requests;
		{
			std::scoped_lock lock(queueMutex);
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
		applyMoves();
		applyReloads();
		resource::AssetLifecycleManager::instance().tick(deltaTime);
		// After the releases: the memory they free may let a waiting load start.
		resource::ResourceLoadScheduler::instance().pump();
	}

}
