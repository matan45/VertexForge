#pragma once

#include "components/Components.hpp"
#include "data/DTOs.hpp"
#include "data/EditorMode.hpp"
#include "data/EntityConversion.hpp"
#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/physics/PhysicsEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "impl/scene/EntityQueryService.hpp"
#include "impl/scene/EntityStateService.hpp"
#include "impl/scene/HierarchyService.hpp"
#include "impl/scene/ScenePersistenceService.hpp"
#include "impl/scene/TransformComponentService.hpp"
#include "impl/world/WorldSectorServiceImpl.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "world/WorldDefinitionSerialization.hpp"
#include "world/WorldSectorSerialization.hpp"

#include <doctest.h>
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// The REAL WorldSectorServiceImpl over a private scene graph and the real scene services. Only what
// lives behind Graphics and Physics is stubbed. No test constructed the service before VK-1846.
namespace world_test
{
    namespace fs = std::filesystem;

    // Runs once, after the dispatcher was cleared and before the services of the next fixture subscribe: for a handler that
    // hears of Play before the world service does, as in the Editor.
    inline std::function<void()> subscribeBeforeServices;

    struct WorldServiceFixture
    {
        // Declared first, so it runs before any service registers a handler.
        struct ClearDispatcher
        {
            ClearDispatcher()
            {
                events::EventDispatcher::instance().clear();
                scene::EntityRegistry::init(); // UUID lookups (idempotent): a filtered run has nobody else to do it
                if (const auto subscribe = std::exchange(subscribeBeforeServices, nullptr))
                    subscribe();
            }
        } clearDispatcher;

        fs::path project;
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;
        services::EntityStateService entityState;
        services::HierarchyService hierarchy;
        services::EntityQueryService entityQuery;
        services::TransformComponentService transforms;
        services::ScenePersistenceService persistence;
        services::WorldSectorServiceImpl worldService;

        explicit WorldServiceFixture(const char* directory)
            : project(makeDirectory(directory))
            , sceneGraph(std::make_shared<scene::SceneGraphSystem>())
            , entityState(sceneGraph)
            , hierarchy(sceneGraph)
            , entityQuery(sceneGraph)
            , transforms(sceneGraph)
            , persistence(sceneGraph, &entityState)
            , worldService(sceneGraph)
        {
            auto& d = events::EventDispatcher::instance();
            entityState.registerEventHandlers(d);
            hierarchy.registerEventHandlers(d);
            entityQuery.registerEventHandlers(d);
            transforms.registerEventHandlers(d);
            persistence.registerEventHandlers(d);
            worldService.registerEventHandlers();

            // No render service has a handler here, as in the Runtime (VK-1899).
            d.registerQueryHandler<events::physics::HasRigidBodyQuery>(
                [](const events::physics::HasRigidBodyQuery&) { return false; });
            // VK-1865: Play streams around the primary camera; without one, around the last published
            // camera position (the origin until a test publishes one).
            d.registerQueryHandler<events::scene::GetPrimaryCameraQuery>(
                [](const events::scene::GetPrimaryCameraQuery&) -> std::optional<services::EntityHandle>
                { return std::nullopt; });
            d.registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [this](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    config::ProjectConfig config;
                    config.projectName = "WorldTest";
                    config.workingDirectory = project.string();
                    return config;
                });
        }

        ~WorldServiceFixture()
        {
            worldService.clearWorld();
            // Handlers first (they capture the services), then the entities this scene graph made.
            events::EventDispatcher::instance().clear();
            sceneGraph->clearScene();
            scene::EntityRegistry::getRegistry().destroy(sceneGraph->GetRoot().getHandle());
            std::error_code ec;
            fs::remove_all(project, ec);
        }

        WorldServiceFixture(const WorldServiceFixture&) = delete;
        WorldServiceFixture& operator=(const WorldServiceFixture&) = delete;

        static fs::path makeDirectory(const char* name)
        {
            const fs::path directory = fs::temp_directory_path() / name;
            std::error_code ec;
            // A virus scanner may hold a file of the last run for a moment.
            for (int attempt = 0; attempt < 50 && fs::exists(directory, ec); ++attempt)
            {
                if (attempt > 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                fs::remove_all(directory, ec);
            }
            REQUIRE_FALSE(fs::exists(directory, ec));
            fs::create_directories(directory);
            return fs::weakly_canonical(directory);
        }

        std::string worldPath() const { return (project / "Test.vfworld").string(); }

        // Sectors of 100 units, no edit-mode streaming: nothing loads or unloads by itself.
        void createWorld()
        {
            world::SectorConfig sectors;
            sectors.sectorWorldSize = 100.0f;
            REQUIRE(worldService.createWorld("Test", worldPath(), sectors, world::SectorStreamingConfig{}));
        }

        // The file of a second, empty world.
        std::string writeOtherWorld()
        {
            world::WorldDefinition other;
            other.name = "Other";
            const std::string path = (project / "Other.vfworld").string();
            REQUIRE(world::WorldDefinitionSerialization::save(other, path));
            return path;
        }

        // What a scene load does to the service: the clear, then the new scene's world, if it has one.
        // The entities stay alive.
        void switchScene(const std::string& worldFile = {})
        {
            events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});
            if (!worldFile.empty())
                REQUIRE(worldService.loadWorld(worldFile));
        }

        // Frames until `done`: a sector read may run on a JobSystem worker, when an earlier test
        // left the JobSystem running.
        bool updateUntil(const std::function<bool()>& done)
        {
            for (int frame = 0; frame < 1000; ++frame)
            {
                worldService.update();
                if (done())
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        }

        void updateFrames(int count)
        {
            for (int frame = 0; frame < count; ++frame)
                worldService.update();
        }

        static uint64_t uuidOf(services::EntityHandle entity)
        {
            return scene::Entity(services::internal::fromHandle(entity)).getUUID().getValue();
        }

        static bool alive(uint64_t uuid) { return scene::EntityRegistry::findByUUID(uuid) != entt::null; }

        services::EntityHandle createEntity(const std::string& name, const glm::vec3& position,
                                            std::optional<services::EntityHandle> parent = std::nullopt)
        {
            events::scene::CreateEntityCommand create;
            create.name = name;
            create.parent = parent;
            const auto entity = events::EventDispatcher::instance().execute(create);
            REQUIRE(entity.isValid());
            moveTo(entity, position);
            return entity;
        }

        void moveTo(services::EntityHandle entity, const glm::vec3& position)
        {
            events::scene::SetTransformCommand move;
            move.entity = entity;
            move.transform.position = position;
            events::EventDispatcher::instance().execute(move);
        }

        bool deleteEntity(services::EntityHandle entity)
        {
            events::scene::DeleteEntityCommand command;
            command.entity = entity;
            return events::EventDispatcher::instance().execute(command);
        }

        // Entity JSON as a clipboard copy or an undo entry holds it.
        std::string jsonAt(const glm::vec3& position)
        {
            const auto entity = createEntity("Template", position);
            events::scene::CopyEntityToJsonQuery copy;
            copy.entity = entity;
            const std::string json = events::EventDispatcher::instance().query(copy);
            REQUIRE_FALSE(json.empty());
            REQUIRE(deleteEntity(entity));
            return json;
        }

        services::EntityHandle instantiate(const std::string& json,
                                           std::optional<services::EntityHandle> parent = std::nullopt)
        {
            events::scene::InstantiateEntityFromJsonCommand command;
            command.jsonText = json;
            command.parent = parent;
            const auto entity = events::EventDispatcher::instance().execute(command);
            REQUIRE(entity.has_value());
            return *entity;
        }

        void setMode(services::EditorMode previous, services::EditorMode current)
        {
            events::editor::EditorModeChangedNotification mode;
            mode.previousMode = previous;
            mode.currentMode = current;
            events::EventDispatcher::instance().publish(mode);
        }

        // Every (sector, position in its list) that names the entity; one entry is the healthy case.
        std::vector<world::SectorCoord> listings(uint64_t uuid)
        {
            std::vector<world::SectorCoord> found;
            const auto& manager = worldService.getSectorManager();
            for (const auto& coord : manager.getAllSectorCoords())
            {
                const auto* sector = manager.getSector(coord);
                for (const uint64_t listed : sector->entityUUIDs)
                {
                    if (listed == uuid)
                        found.push_back(coord);
                }
            }
            return found;
        }

        bool assigned(uint64_t uuid) { return worldService.getSectorManager().hasEntitySector(uuid); }

        void checkOnlyIn(uint64_t uuid, const world::SectorCoord& coord)
        {
            const auto found = listings(uuid);
            REQUIRE(found.size() == 1);
            CHECK(found[0].x == coord.x);
            CHECK(found[0].z == coord.z);
            CHECK(assigned(uuid));
        }

        // The root entity UUIDs a sector's file holds.
        std::vector<uint64_t> savedUUIDs(const world::SectorCoord& coord)
        {
            const auto* sector = worldService.getSectorManager().getSector(coord);
            REQUIRE(sector != nullptr);
            REQUIRE_FALSE(sector->filePath.empty());
            std::vector<nlohmann::json> entities;
            REQUIRE(world::WorldSectorSerialization::loadSector(sector->filePath, entities));
            std::vector<uint64_t> uuids;
            for (const auto& entity : entities)
                uuids.push_back(entity.at("uuid").get<uint64_t>());
            std::sort(uuids.begin(), uuids.end());
            return uuids;
        }

        world::WorldDefinition worldFile() const
        {
            world::WorldDefinition definition;
            REQUIRE(world::WorldDefinitionSerialization::load(worldPath(), definition));
            return definition;
        }

        std::size_t staleCopiesInWorldFile() const { return worldFile().staleCopies.size(); }

        // As a build from before VK-1953 left the world file: it marked no old copies.
        void unmarkStaleCopies() const
        {
            world::WorldDefinition definition = worldFile();
            REQUIRE_FALSE(definition.staleCopies.empty());
            definition.staleCopies.clear();
            REQUIRE(world::WorldDefinitionSerialization::save(definition, worldPath()));
        }

        world::SectorState stateOf(const world::SectorCoord& coord)
        {
            const auto* sector = worldService.getSectorManager().getSector(coord);
            REQUIRE(sector != nullptr);
            return sector->state;
        }

        bool dirty(const world::SectorCoord& coord)
        {
            const auto* sector = worldService.getSectorManager().getSector(coord);
            return sector && sector->dirty;
        }

        // Opens the saved world as an editor restart does: no streamed entity is alive.
        void reopenWorld(const std::vector<services::EntityHandle>& savedEntities)
        {
            worldService.clearWorld();
            for (const auto entity : savedEntities)
                REQUIRE(deleteEntity(entity));
            REQUIRE(worldService.loadWorld(worldPath()));
        }
    };
}
