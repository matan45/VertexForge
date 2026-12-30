#pragma once

#include "test_scene_stubs.hpp"
#include "test_world_service_fixture.hpp"

#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "impl/components/LightComponentService.hpp"
#include "print/Log.hpp"

#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>

// VK-1845: the world service fixture with a light service (a component edit that sets no dirty flag), the queries of
// WorldInspectionEvents.hpp, and helpers for sector files and logged lines.
namespace world_test
{
    namespace we = events::world;

    using Coords = std::vector<world::SectorCoord>;
    using Uuids = std::vector<uint64_t>;

    inline const world::SectorCoord home(2, 1);
    inline const glm::vec3 homePosition(250.0f, 0.0f, 150.0f); // the middle of `home`
    inline const world::SectorCoord origin(0, 0);
    inline const glm::vec3 originPosition(50.0f, 0.0f, 50.0f);

    struct InspectionFixture : WorldServiceFixture
    {
        services::LightComponentService lights;

        explicit InspectionFixture(const char* directory) : WorldServiceFixture(directory)
        {
            lights.registerEventHandlers(dispatcher());
            test_scene_stubs::stubCommand<events::physics::AddColliderCommand>();
            test_scene_stubs::stubCommand<events::physics::SetPhysicsPositionCommand>();
            test_scene_stubs::stubCommand<events::physics::SetPhysicsRotationCommand>();
        }

        static events::EventDispatcher& dispatcher() { return events::EventDispatcher::instance(); }
        static entt::registry& registry() { return scene::EntityRegistry::getRegistry(); }
        static entt::entity raw(services::EntityHandle entity) { return services::internal::fromHandle(entity); }

        void play() { setMode(services::EditorMode::Edit, services::EditorMode::Play); }
        void stop() { setMode(services::EditorMode::Play, services::EditorMode::Edit); }

        // An entity in its sector's file.
        services::EntityHandle createSaved(const std::string& name, const glm::vec3& position)
        {
            const auto entity = createEntity(name, position);
            updateFrames(1);
            REQUIRE(worldService.saveWorld({}));
            return entity;
        }

        static services::WorldFileStatus fileStatus(bool compareContent = false)
        {
            we::GetWorldFileStatusQuery query;
            query.compareContent = compareContent;
            return dispatcher().query(query);
        }

        static services::WorldStreamingStatus streaming()
        {
            return dispatcher().query(we::GetWorldStreamingStatusQuery{});
        }

        bool settle() { return updateUntil([] { return streaming().settled; }); }

        static services::WorldSectorContents contents(const world::SectorCoord& coord, uint8_t gridIndex = 0)
        {
            we::GetSectorContentsQuery query;
            query.gridIndex = gridIndex;
            query.coord = coord;
            return dispatcher().query(query);
        }

        static services::EntitySectorInfo sectorOf(services::EntityHandle entity)
        {
            we::GetEntitySectorQuery query;
            query.entity = entity;
            return dispatcher().query(query);
        }

        static services::SectorUnloadCheck unloadCheck(const world::SectorCoord& coord, uint8_t gridIndex = 0)
        {
            we::GetSectorUnloadCheckQuery query;
            query.gridIndex = gridIndex;
            query.coord = coord;
            return dispatcher().query(query);
        }

        static bool setCentre(const std::optional<glm::vec3>& position)
        {
            we::SetStreamingTestCentreCommand command;
            command.position = position;
            return dispatcher().execute(command);
        }

        static void setSpatiallyLoaded(services::EntityHandle entity, bool spatiallyLoaded)
        {
            events::scene::SetEntitySpatiallyLoadedCommand command;
            command.entity = entity;
            command.spatiallyLoaded = spatiallyLoaded;
            REQUIRE(dispatcher().execute(command));
        }

        static bool reparent(services::EntityHandle entity, services::EntityHandle newParent)
        {
            events::scene::ReparentEntityCommand command;
            command.entity = entity;
            command.newParent = newParent;
            return dispatcher().execute(command);
        }

        // A component edit: like most of them, it tells the world service nothing.
        static void setIntensity(services::EntityHandle entity, float intensity)
        {
            events::scene::SetPointLightDataCommand command;
            command.entity = entity;
            command.lightData.intensity = intensity;
            REQUIRE(dispatcher().execute(command));
        }

        static float intensityOf(uint64_t uuid)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            const auto* light = registry().try_get<components::PointLightComponent>(entity);
            REQUIRE(light != nullptr);
            return light->intensity;
        }

        static float positionX(uint64_t uuid)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            return registry().get<components::TransformComponent>(entity).position.x;
        }

        // The saved JSON of a root entity.
        static nlohmann::json savedEntity(const std::string& sectorFile, uint64_t uuid)
        {
            std::vector<nlohmann::json> entities;
            REQUIRE(world::WorldSectorSerialization::loadSector(sectorFile, entities));
            for (const auto& entity : entities)
            {
                if (entity.at("uuid").get<uint64_t>() == uuid)
                    return entity;
            }
            FAIL("the sector file does not hold the entity");
            return {};
        }

        std::string sectorFile(const world::SectorCoord& coord)
        {
            const auto* sector = worldService.getSectorManager().getSector(coord);
            REQUIRE(sector != nullptr);
            REQUIRE_FALSE(sector->filePath.empty());
            return sector->filePath;
        }

        static void setEditModeStreaming()
        {
            we::SetStreamingConfigOverrideCommand command;
            command.config = dispatcher().query(we::GetPersistedStreamingConfigQuery{});
            command.config.editModeStreaming = true;
            dispatcher().execute(command);
        }

        bool loadAndWait(const world::SectorCoord& coord)
        {
            return worldService.loadSector(0, coord) &&
                   updateUntil([&] { return stateOf(coord) == world::SectorState::Loaded; });
        }
    };

    inline std::string bytesOf(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    inline void overwrite(const fs::path& path, std::string_view text)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << text;
    }

    inline Uuids sorted(Uuids uuids)
    {
        std::sort(uuids.begin(), uuids.end());
        return uuids;
    }

    // Counts the errors (or the lines of another level) with `text` logged since construction.
    class LoggedErrors
    {
    public:
        int count(std::string_view text, util::LogLevel level = util::LogLevel::Error) const
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            return static_cast<int>(std::count_if(
                util::imguiConsoleBuffer.begin(), util::imguiConsoleBuffer.end(), [&](const util::LogEntry& entry)
                {
                    return entry.sequenceNumber >= firstNewSequence && entry.level == level &&
                           entry.message.find(text) != std::string::npos;
                }));
        }

    private:
        uint64_t firstNewSequence = util::logSequenceCounter.load();
    };
}
