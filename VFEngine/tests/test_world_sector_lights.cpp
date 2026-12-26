#include <doctest.h>

#include "test_world_service_fixture.hpp"
#include "events/render/LightStreamingEvents.hpp"
#include "print/Log.hpp"

#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

// VK-1899: the world service tells the light streaming which lights a sector brings in. Only the editor has that
// service. In the Runtime the command threw, so no sector with a light finished loading, and no sector unloaded.

using world_test::WorldServiceFixture;

namespace
{
    const world::SectorCoord lampSector(1, 2);
    const glm::vec3 lampPosition(150.0f, 0.0f, 250.0f);

    services::EntityHandle createLamp(WorldServiceFixture& f)
    {
        const auto lamp = f.createEntity("Lamp", lampPosition);
        scene::EntityRegistry::getRegistry().emplace<components::PointLightComponent>(
            services::internal::fromHandle(lamp));
        return lamp;
    }

    // Counts the errors about `command` logged since construction.
    class LightErrors
    {
    public:
        int count(const std::string& command) const
        {
            int found = 0;
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const util::LogEntry& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstNewSequence && entry.level == util::LogLevel::Error &&
                    entry.message.find("[WorldSector] " + command + " failed: ") != std::string::npos)
                {
                    ++found;
                }
            }
            return found;
        }

    private:
        uint64_t firstNewSequence = util::logSequenceCounter.load();
    };
}

TEST_SUITE("WorldSectorLights")
{
    TEST_CASE("World mode works without a render service")
    {
        const LightErrors errors;
        WorldServiceFixture f("VertexForge_VK1899_NoRenderer");
        const uint64_t lamp = f.uuidOf(createLamp(f));
        f.createWorld();
        REQUIRE(f.stateOf(lampSector) == world::SectorState::Loaded);

        REQUIRE(f.worldService.unloadSector(0, lampSector));
        CHECK(f.stateOf(lampSector) == world::SectorState::Unloaded);
        REQUIRE(f.updateUntil([&] { return !f.alive(lamp); }));

        REQUIRE(f.worldService.loadSector(0, lampSector));
        REQUIRE(f.updateUntil([&] { return f.alive(lamp) && f.stateOf(lampSector) == world::SectorState::Loaded; }));
        const auto entity = scene::EntityRegistry::findByUUID(lamp);
        CHECK(scene::EntityRegistry::getRegistry().all_of<components::PointLightComponent>(entity));

        f.worldService.clearWorld();
        CHECK_FALSE(f.worldService.isWorldMode());
        REQUIRE(f.worldService.loadWorld(f.worldPath()));
        CHECK(f.worldService.isWorldMode());

        // publish() swallows what a subscriber throws, so look at what the clear left behind.
        f.switchScene();
        CHECK_FALSE(f.worldService.isWorldMode());

        CHECK(errors.count("RegisterSectorLights") == 0); // a missing handler is no error
        CHECK(errors.count("UnregisterSectorLights") == 0);
    }

    TEST_CASE("an error in the light streaming is logged once and stops no sector")
    {
        namespace ls = events::render::lightstreaming;
        const LightErrors errors;
        WorldServiceFixture f("VertexForge_VK1899_LightErrors");
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerCommandHandler<ls::RegisterSectorLightsCommand>(
            [](const ls::RegisterSectorLightsCommand&) { throw std::runtime_error("no light buffer"); });
        dispatcher.registerCommandHandler<ls::UnregisterSectorLightsCommand>(
            [](const ls::UnregisterSectorLightsCommand&) { throw std::runtime_error("unknown sector"); });

        const uint64_t lamp = f.uuidOf(createLamp(f));
        f.createWorld();
        for (int round = 0; round < 2; ++round)
        {
            CAPTURE(round);
            REQUIRE(f.stateOf(lampSector) == world::SectorState::Loaded);
            REQUIRE(f.worldService.unloadSector(0, lampSector));
            REQUIRE(f.updateUntil([&] { return !f.alive(lamp); }));
            REQUIRE(f.worldService.loadSector(0, lampSector));
            REQUIRE(f.updateUntil([&] { return f.alive(lamp) && f.stateOf(lampSector) == world::SectorState::Loaded; }));
        }

        CHECK(errors.count("RegisterSectorLights") == 1);
        CHECK(errors.count("UnregisterSectorLights") == 1);
    }

    TEST_CASE("a new world, a sector load and a sector unload report the sector's lights")
    {
        namespace ls = events::render::lightstreaming;
        std::vector<ls::RegisterSectorLightsCommand> registered;
        std::vector<uint64_t> unregistered;

        WorldServiceFixture f("VertexForge_VK1899_Lights");
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerCommandHandler<ls::RegisterSectorLightsCommand>(
            [&](const ls::RegisterSectorLightsCommand& command) { registered.push_back(command); });
        dispatcher.registerCommandHandler<ls::UnregisterSectorLightsCommand>(
            [&](const ls::UnregisterSectorLightsCommand& command) { unregistered.push_back(command.sectorId); });

        const auto lamp = createLamp(f);
        const uint64_t uuid = f.uuidOf(lamp);
        f.createEntity("Rock", glm::vec3(10.0f, 0.0f, 10.0f)); // a sector without a light reports nothing
        const uint64_t sectorId = world::sectorRegistrationId(0, lampSector);

        f.createWorld();
        REQUIRE(registered.size() == 1);
        CHECK(registered[0].sectorId == sectorId);
        CHECK(registered[0].lightEntityIds ==
              std::vector<uint32_t>{static_cast<uint32_t>(services::internal::fromHandle(lamp))});

        REQUIRE(f.worldService.unloadSector(0, lampSector));
        CHECK(unregistered == std::vector<uint64_t>{sectorId});
        REQUIRE(f.updateUntil([&] { return !f.alive(uuid); }));

        REQUIRE(f.worldService.loadSector(0, lampSector));
        REQUIRE(f.updateUntil([&] { return registered.size() == 2; }));
        CHECK(registered[1].sectorId == sectorId);
        CHECK(registered[1].lightEntityIds ==
              std::vector<uint32_t>{static_cast<uint32_t>(scene::EntityRegistry::findByUUID(uuid))});
    }

    TEST_CASE("VK-1845: the lights of a sector go with its world")
    {
        namespace ls = events::render::lightstreaming;
        std::vector<uint64_t> registered;
        std::vector<uint64_t> unregistered;

        WorldServiceFixture f("VertexForge_VK1845_Lights");
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerCommandHandler<ls::RegisterSectorLightsCommand>(
            [&](const ls::RegisterSectorLightsCommand& command) { registered.push_back(command.sectorId); });
        dispatcher.registerCommandHandler<ls::UnregisterSectorLightsCommand>(
            [&](const ls::UnregisterSectorLightsCommand& command) { unregistered.push_back(command.sectorId); });

        createLamp(f);
        const std::vector<uint64_t> lampOnly{world::sectorRegistrationId(0, lampSector)};
        f.createWorld();
        REQUIRE(registered == lampOnly);

        SUBCASE("closed") { f.worldService.clearWorld(); }
        SUBCASE("a new scene") { f.switchScene(); }
        SUBCASE("another world is opened") { REQUIRE(f.worldService.loadWorld(f.writeOtherWorld())); }
        SUBCASE("its sector unloaded before")
        {
            REQUIRE(f.worldService.unloadSector(0, lampSector));
            REQUIRE(unregistered == lampOnly);
            f.worldService.clearWorld();
        }
        SUBCASE("Play drops every sector and streams them in again")
        {
            f.setMode(services::EditorMode::Edit, services::EditorMode::Play);
            CHECK(unregistered == lampOnly);
            REQUIRE(f.updateUntil([&] { return registered.size() == 2; }));
        }
        CHECK(unregistered == lampOnly);
    }
}
