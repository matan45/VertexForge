#include "StreamingZoneManager.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include "scene/PrimaryCamera.hpp"
#include "components/Components.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/scene/SceneManagementEvents.hpp"
#include "../../events/scene/StreamingZoneEvents.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <filesystem>
#include <vector>

namespace services
{
    void StreamingZoneManager::registerEventHandlers(events::EventDispatcher& dispatcher)
    {
        dispatcher.registerCommandHandler<events::scene::SetStreamingTriggerZoneCommand>(
            [this](const events::scene::SetStreamingTriggerZoneCommand& cmd)
            {
                return addZone(cmd.boundsMin, cmd.boundsMax, cmd.scenePath);
            });

        dispatcher.registerCommandHandler<events::scene::RemoveStreamingTriggerZoneCommand>(
            [this](const events::scene::RemoveStreamingTriggerZoneCommand& cmd)
            {
                return removeZone(cmd.zoneId);
            });

        dispatcher.registerCommandHandler<events::scene::PreloadSceneCommand>(
            [this](const events::scene::PreloadSceneCommand&)
            {
                // Preloading is a no-op for now - scene files are small enough
                // to load on demand. Can be extended to cache parsed JSON later.
                return true;
            });

        dispatcher.registerQueryHandler<events::scene::IsStreamingSceneLoadedQuery>(
            [this](const events::scene::IsStreamingSceneLoadedQuery& q)
            {
                return isScenePathLoaded(q.scenePath);
            });
    }

    uint32_t StreamingZoneManager::addZone(const glm::vec3& boundsMin, const glm::vec3& boundsMax,
                                            const std::string& scenePath)
    {
        uint32_t id = nextZoneId++;
        StreamingZone zone;
        zone.id = id;
        zone.boundsMin = boundsMin;
        zone.boundsMax = boundsMax;
        zone.scenePath = scenePath;
        zone.sceneName = sceneNamePrefix(scenePath) + std::to_string(id);
        zone.isLoaded = false;

        zones[id] = std::move(zone);
        return id;
    }

    bool StreamingZoneManager::takeLoadedScene(StreamingZone& zone) const
    {
        const std::string prefix = sceneNamePrefix(zone.scenePath);
        for (const auto [entity, additive] :
             scene::EntityRegistry::getRegistry().view<const components::AdditiveSceneComponent>().each())
        {
            if (additive.scenePath != zone.scenePath || !additive.sceneName.starts_with(prefix))
                continue;
            const bool hasZone = std::ranges::any_of(zones, [&additive](const auto& other)
            {
                return other.second.isLoaded && other.second.sceneName == additive.sceneName;
            });
            if (!hasZone)
            {
                zone.sceneName = additive.sceneName;
                return true;
            }
        }
        return false;
    }

    bool StreamingZoneManager::removeZone(uint32_t zoneId)
    {
        // Out of the table first: the unload calls scripts, and they may change the zones.
        const auto removed = zones.extract(zoneId);
        if (removed.empty())
        {
            return false;
        }

        // Unload the scene if it was loaded by this zone
        if (removed.mapped().isLoaded)
        {
            auto& dispatcher = events::EventDispatcher::instance();
            events::scene::UnloadAdditiveSceneCommand cmd;
            cmd.sceneName = removed.mapped().sceneName;
            dispatcher.execute(cmd);
        }
        return true;
    }

    bool StreamingZoneManager::isScenePathLoaded(const std::string& scenePath) const
    {
        for (const auto& [id, zone] : zones)
        {
            if (zone.scenePath == scenePath && zone.isLoaded)
                return true;
        }
        return false;
    }

    void StreamingZoneManager::update()
    {
        if (zones.empty())
        {
            return;
        }

        glm::vec3 cameraPos = getCameraPosition();
        auto& dispatcher = events::EventDispatcher::instance();

        // The unload of a scene calls scripts, and they may add and remove zones.
        std::vector<uint32_t> ids;
        ids.reserve(zones.size());
        for (const auto& [id, zone] : zones)
            ids.push_back(id);

        for (const uint32_t id : ids)
        {
            const auto found = zones.find(id);
            if (found == zones.end())
                continue;
            StreamingZone& zone = found->second;
            bool inZone = isPointInAABB(cameraPos, zone.boundsMin, zone.boundsMax);

            if (inZone && !zone.isLoaded)
            {
                bool accepted = takeLoadedScene(zone);
                if (!accepted)
                {
                    events::scene::IsSceneLoadedQuery taken;
                    taken.sceneName = zone.sceneName;
                    taken.orWaiting = true;
                    while (dispatcher.query(taken)) // by a scene of a save slot
                        taken.sceneName = sceneNamePrefix(zone.scenePath) + std::to_string(nextZoneId++);
                    zone.sceneName = taken.sceneName;

                    events::scene::LoadSceneAdditiveCommand cmd;
                    cmd.scenePath = zone.scenePath;
                    cmd.sceneName = zone.sceneName;
                    accepted = dispatcher.execute(cmd); // only queues the load, so nobody has changed the zones
                }
                if (accepted)
                {
                    zone.isLoaded = true;

                    events::scene::StreamingZoneActivatedNotification notif;
                    notif.zoneId = zone.id;
                    notif.scenePath = zone.scenePath;
                    dispatcher.publish(notif);
                }
            }
            else if (!inZone && zone.isLoaded)
            {
                // Also when the unload finds nothing: the load failed, or a script has unloaded the scene.
                zone.isLoaded = false;

                events::scene::StreamingZoneDeactivatedNotification notif;
                notif.zoneId = zone.id;
                notif.scenePath = zone.scenePath;

                events::scene::UnloadAdditiveSceneCommand cmd;
                cmd.sceneName = zone.sceneName;
                dispatcher.execute(cmd);
                dispatcher.publish(notif);
            }
        }
    }

    bool StreamingZoneManager::isPointInAABB(const glm::vec3& point, const glm::vec3& min,
                                              const glm::vec3& max) const
    {
        return point.x >= min.x && point.x <= max.x &&
               point.y >= min.y && point.y <= max.y &&
               point.z >= min.z && point.z <= max.z;
    }

    glm::vec3 StreamingZoneManager::getCameraPosition() const
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity camera = scene::findGameCamera(registry);
        return camera != entt::null ? scene::composeWorldPosition(registry, camera) : glm::vec3(0.0f);
    }

    std::string StreamingZoneManager::sceneNamePrefix(const std::string& scenePath)
    {
        return std::filesystem::path(scenePath).stem().string() + "_zone_";
    }
}
