#include "PlayArrivals.hpp"
#include "../SceneSubtreeUtils.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/SceneManagementEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"

#include <utility>

namespace services
{
    void PlayArrivals::subscribe()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        subscriptions.emplace_back(dispatcher.subscribe<::events::scene::SceneLoadedNotification>(
            [this](const ::events::scene::SceneLoadedNotification&) { addScene(); }));
        subscriptions.emplace_back(dispatcher.subscribe<::events::scene::AdditiveSceneLoadedNotification>(
            [this](const ::events::scene::AdditiveSceneLoadedNotification& loaded) { addSubtree(loaded.rootEntity); }));
        // Not when the sector is complete: the scripts of the entity start in this frame.
        subscriptions.emplace_back(dispatcher.subscribe<::events::world::SectorEntitySpawnedNotification>(
            [this](const ::events::world::SectorEntitySpawnedNotification& spawned) { addSubtree(spawned.entity); }));
        subscriptions.emplace_back(dispatcher.subscribe<::events::scene::PrefabInstantiatedNotification>(
            [this](const ::events::scene::PrefabInstantiatedNotification& prefab) { addSubtree(prefab.rootEntity); }));
        // A copy, a paste, and the undo of a delete.
        subscriptions.emplace_back(dispatcher.subscribe<::events::scene::EntityCreatedNotification>(
            [this](const ::events::scene::EntityCreatedNotification& created) { addSubtree(created.entity); }));
        // An entity id comes back after many deletes, and then it is another entity.
        subscriptions.emplace_back(dispatcher.subscribe<::events::scene::EntityDeletedNotification>(
            [this](const ::events::scene::EntityDeletedNotification& deleted) { forget(deleted.entity); }));
    }

    void PlayArrivals::unsubscribe()
    {
        subscriptions.clear();
    }

    void PlayArrivals::begin()
    {
        std::scoped_lock lock(mutex);
        running = true;
        sceneArrived = true;
        arrivedRoots.clear();
        waiting.clear();
        seen.clear();
    }

    void PlayArrivals::end()
    {
        std::scoped_lock lock(mutex);
        running = false;
        sceneArrived = false;
        arrivedRoots.clear();
        waiting.clear();
        seen.clear();
    }

    void PlayArrivals::addSubtree(EntityHandle root)
    {
        std::scoped_lock lock(mutex);
        if (running)
            arrivedRoots.push_back(root);
    }

    void PlayArrivals::addScene()
    {
        std::scoped_lock lock(mutex);
        sceneArrived = running;
    }

    void PlayArrivals::forget(EntityHandle entity)
    {
        std::scoped_lock lock(mutex);
        seen.erase(entity);
    }

    std::vector<EntityHandle> PlayArrivals::take()
    {
        std::scoped_lock lock(mutex);
        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<EntityHandle> starting;

        std::erase_if(waiting, [&](EntityHandle handle)
        {
            const entt::entity entity = internal::fromHandle(handle);
            if (!registry.valid(entity))
                return true;
            if (!scene::isActiveInScene(registry, entity))
                return false;
            if (filter(registry, entity))
                starting.push_back(handle);
            return true;
        });

        const auto add = [&](EntityHandle handle)
        {
            const entt::entity entity = internal::fromHandle(handle);
            if (!filter(registry, entity) || scene::isInEditorSandbox(registry, entity) || !seen.insert(handle).second)
                return;
            (scene::isActiveInScene(registry, entity) ? starting : waiting).push_back(handle);
        };

        if (std::exchange(sceneArrived, false))
        {
            // The scene before it was cleared without a word about its entities.
            std::erase_if(seen, [&registry](EntityHandle handle)
                          { return !registry.valid(internal::fromHandle(handle)); });
            for (const entt::entity entity : registry.view<entt::entity>())
                add(internal::toHandle(entity));
        }
        for (const EntityHandle root : std::exchange(arrivedRoots, {}))
        {
            if (!registry.valid(internal::fromHandle(root)))
                continue;
            for (const EntityHandle handle :
                 internal::collectSubtreeHandles(scene::Entity(internal::fromHandle(root))))
                add(handle);
        }
        return starting;
    }
}
