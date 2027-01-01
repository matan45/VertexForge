#pragma once

#include "test_play_scene_fixture.hpp"

#include "serialization/SceneSerialization.hpp"

#include <doctest.h>

#include <fstream>
#include <string>
#include <vector>

// VK-1950: a scene file and a world that share the entities, with the real scene, world and editor-mode services.
namespace world_test
{
    struct OwnershipFixture : PlaySceneFixture
    {
        static constexpr const char* sceneName = "Level.vfScene";

        explicit OwnershipFixture(const char* directory) : PlaySceneFixture(directory)
        {
            REQUIRE(persistence.newScene());
        }

        std::string scenePath(const char* file = sceneName) const { return (project / file).string(); }

        bool save(bool withWorld = true) { return saveSceneCommand(sceneName, withWorld); }

        // As in the next editor session, and waits until every entity of the scene is in its sector.
        void reopen(const char* file = sceneName)
        {
            open(scenePath(file));
            REQUIRE(updateUntil([] { return fileStatus().waitingEntities == 0 && !isLoading(); }));
        }

        static bool isLoading()
        {
            const auto status = streaming();
            return status.pendingFileLoads + status.pendingEntitySpawns + status.pendingEntityUnloads +
                       status.loadingSectors > 0;
        }

        std::vector<nlohmann::json> savedRootEntities(const char* file = sceneName) const
        {
            const auto scene = nlohmann::json::parse(bytesOf(project / file));
            return scene.at("root").value("children", nlohmann::json::array());
        }

        // The root entities in the scene file, sorted.
        Uuids savedRoots(const char* file = sceneName) const
        {
            Uuids uuids;
            for (const auto& entity : savedRootEntities(file))
                uuids.push_back(entity.at("uuid").get<uint64_t>());
            return sorted(uuids);
        }

        float savedRootX(uint64_t uuid) const
        {
            for (const auto& entity : savedRootEntities())
            {
                if (entity.at("uuid").get<uint64_t>() == uuid)
                    return entity.at("transform").at("position").at(0).get<float>();
            }
            FAIL("the scene file does not hold the entity");
            return 0.0f;
        }

        // The entities below the scene root, sorted: one that exists twice is listed twice.
        Uuids liveRoots() const
        {
            Uuids uuids;
            for (auto& child : sceneGraph->GetRoot().getChildren())
                uuids.push_back(child.getUUID().getValue());
            return sorted(uuids);
        }

        services::EntityHandle live(uint64_t uuid) const
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            return services::internal::toHandle(entity);
        }

        bool isLoaded(const world::SectorCoord& coord) { return stateOf(coord) == world::SectorState::Loaded; }

        void setDynamic(services::EntityHandle entity)
        {
            registry().get<components::TransformComponent>(raw(entity)).isStatic = false;
        }

        // A file of the time before VK-1950: a copy of every entity, and no list of open sectors.
        void writeOldScene()
        {
            scene::Entity root = sceneGraph->GetRoot();
            root.getComponent<components::WorldSectorComponent>().openSectors.clear();
            REQUIRE(serialization::SceneSerialization::saveScene(*sceneGraph, scenePath()));
        }

        static void lookFrom(const glm::vec3& position)
        {
            events::render::CameraPositionUpdatedNotification camera;
            camera.position = position;
            dispatcher().publish(camera);
        }
    };

    // Keeps a file open: others may read it, nobody can replace it.
    struct LockedFile
    {
        std::ifstream reader;
        explicit LockedFile(const std::string& path) : reader(path, std::ios::binary) { REQUIRE(reader.is_open()); }
    };
}
