#include <doctest.h>

#include "test_world_service_fixture.hpp"

// VK-1899: only the editor has the render services that a world talks to. In the Runtime a command without a handler
// threw, so no sector with a light finished loading, and no sector unloaded.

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
}

TEST_SUITE("WorldWithoutRenderer")
{
    TEST_CASE("World mode works without a render service")
    {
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
    }
}
