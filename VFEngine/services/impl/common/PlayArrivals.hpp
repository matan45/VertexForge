#pragma once

#include "../../data/EntityHandle.hpp"
#include "../../events/EventDispatcher.hpp"

#include <entt/entt.hpp>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace services
{
    // For a handler that starts something for an entity in Play. It collects what is alive when Play starts and what
    // joins the running game: a scene, an entity of a streamed sector, a prefab, a copy, a paste. Each entity is handed
    // out once per Play, so nothing starts twice. One that is switched off, or below a parent that is, waits until it
    // is on. An open prefab never counts.
    class PlayArrivals
    {
    public:
        // Whether the entity has something for this handler.
        using Filter = bool (*)(const entt::registry& registry, entt::entity entity);

        explicit PlayArrivals(Filter filter) : filter(filter) {}

        void subscribe();
        void unsubscribe();

        void begin(); // Play starts: everything that is alive
        void end();

        // What to start now. Call it once per frame in Play, not in a notification: the components of a prefab are only
        // complete after it. The rest of an entity's sector may still be on its way.
        [[nodiscard]] std::vector<EntityHandle> take();

    private:
        void addSubtree(EntityHandle root);
        void addScene();
        void forget(EntityHandle entity);

        Filter filter;
        std::vector<::events::ScopedSubscription> subscriptions;

        std::mutex mutex; // a prefab may come from a script, on a worker
        bool running = false;
        bool sceneArrived = false;
        std::vector<EntityHandle> arrivedRoots;
        std::vector<EntityHandle> waiting;                         // switched off
        std::unordered_set<EntityHandle, EntityHandle::Hash> seen; // waiting or handed out
    };
}
