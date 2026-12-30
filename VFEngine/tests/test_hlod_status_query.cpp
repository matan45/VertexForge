#include <doctest.h>

#include "test_repo_scan_helpers.hpp"
#include "test_world_service_fixture.hpp"

#include "events/world/HLODEvents.hpp"
#include "world/HLODSerialization.hpp"
#include "world/WorldDefinitionSerialization.hpp"

#include <regex>

// VK-1848: GetHLODStatusQuery was declared and exported in the SDK, but nothing handled it, so every
// caller threw.

namespace hlod = events::world::hlod;
using world_test::WorldServiceFixture;

namespace
{
    world::HLODProxyInfo statusOf(const world::HLODCellCoord& cell)
    {
        hlod::GetHLODStatusQuery query;
        query.coord = cell;
        return events::EventDispatcher::instance().query(query);
    }
}

TEST_SUITE("HLODStatusQuery")
{
    TEST_CASE("VK-1848: every HLOD command and query has a handler")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string events = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/services/events/world/HLODEvents.hpp"));
        const std::string service = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/services/impl/world/WorldSectorServiceImpl.cpp"));
        REQUIRE_FALSE(service.empty());

        const std::regex declaration(R"(struct\s+(\w+(Command|Query))\s*:)");
        int count = 0;
        for (std::sregex_iterator it(events.begin(), events.end(), declaration), end; it != end; ++it, ++count)
        {
            const std::string name = (*it)[1].str();
            CAPTURE(name);
            CHECK(service.find("Handler<::events::world::hlod::" + name + ">") != std::string::npos);
        }
        CHECK(count >= 9);
    }

    TEST_CASE("VK-1848: a cell without a bake is a normal answer")
    {
        WorldServiceFixture f("VertexForge_VK1848_NoBake");
        const world::HLODCellCoord cell(3, -4, 1);

        const auto closed = statusOf(cell); // no world open
        CHECK(closed.cellCoord == cell);
        CHECK_FALSE(closed.generated);
        CHECK(closed.hlodFilePath.empty());

        f.createWorld();
        CHECK_FALSE(statusOf(cell).generated);
        const world::HLODCellCoord unknownTier(0, 0, 200);
        CHECK(statusOf(unknownTier).cellCoord == unknownTier);
        CHECK_FALSE(statusOf(unknownTier).generated);
    }

    TEST_CASE("VK-1848: a baked cell reports its file, bounds and counts")
    {
        WorldServiceFixture f("VertexForge_VK1848_Baked");
        const world::HLODCellCoord cell(0, 0, 1);
        const std::string bakePath = (f.project / "cell_0_0_hlod1.vfHLOD").string();

        world::HLODFileData bake;
        bake.header.tier = 1;
        bake.header.cellSize = 2;
        bake.header.aabbMinX = -1.0f;
        bake.header.aabbMinY = -2.0f;
        bake.header.aabbMinZ = -3.0f;
        bake.header.aabbMaxX = 4.0f;
        bake.header.aabbMaxY = 5.0f;
        bake.header.aabbMaxZ = 6.0f;
        bake.header.submeshCount = 1;
        bake.header.totalVertexCount = 3;
        bake.header.totalIndexCount = 3;
        bake.submeshes.resize(1);
        bake.vertices.resize(3);
        bake.indices = {0, 1, 2};
        REQUIRE(world::HLODSerialization::save(bakePath, bake));

        world::WorldDefinition definition;
        definition.name = "Baked";
        definition.hlodConfig = world::HLODConfig::defaultConfig();
        definition.hlodConfig.enabled = true;
        definition.hlodCells[cell] = bakePath;
        REQUIRE(world::WorldDefinitionSerialization::save(definition, f.worldPath()));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        const auto status = statusOf(cell);
        CHECK(status.generated);
        CHECK(status.cellCoord == cell);
        CHECK(std::filesystem::equivalent(status.hlodFilePath, bakePath));
        CHECK(status.totalVertices == 3);
        CHECK(status.totalIndices == 3);
        CHECK(status.submeshCount == 1);
        CHECK(status.bounds.min.z == doctest::Approx(-3.0f));
        CHECK(status.bounds.max.x == doctest::Approx(4.0f));

        CHECK_FALSE(statusOf(world::HLODCellCoord(5, 5, 1)).generated);

        // The world still records the bake, but its file is gone.
        std::filesystem::remove(bakePath);
        const auto missing = statusOf(cell);
        CHECK(missing.generated);
        CHECK(missing.totalVertices == 0);

        f.worldService.clearWorld();
        CHECK_FALSE(statusOf(cell).generated);
    }

    TEST_CASE("VK-1845: a bake ends with its world")
    {
        WorldServiceFixture f("VertexForge_VK1845_BakeEnds");
        auto& dispatcher = events::EventDispatcher::instance();
        f.createWorld();
        for (int x = 0; x < 8; ++x) // more than run at once
            f.createEntity("Rock", glm::vec3(static_cast<float>(x) * 100.0f + 50.0f, 0.0f, 50.0f));
        f.updateFrames(1);
        hlod::SetHLODConfigCommand config;
        config.config = world::HLODConfig::defaultConfig();
        dispatcher.execute(config);
        REQUIRE(f.worldService.saveWorld({}));

        const auto progress = [&] { return dispatcher.query(hlod::GetHLODBakeProgressQuery{}); };
        const std::filesystem::path otherWorld = f.project / "other" / "Other.vfworld";
        std::filesystem::create_directories(otherWorld.parent_path());
        const auto createOther = [&]
        {
            return f.worldService.createWorld("Other", otherWorld.string(), world::SectorConfig{},
                                              world::SectorStreamingConfig{});
        };

        REQUIRE(dispatcher.execute(hlod::GenerateAllHLODCommand{}));
        REQUIRE(progress().running); // at least until the next update
        CHECK_FALSE(createOther());
        CHECK(f.worldService.isWorldMode()); // refused before the open world was replaced
        CHECK_FALSE(progress().cancelled);

        SUBCASE("closed") { f.worldService.clearWorld(); }
        SUBCASE("a new scene") { f.switchScene(); }
        SUBCASE("another world is opened") { REQUIRE(f.worldService.loadWorld(f.writeOtherWorld())); }
        CHECK(progress().cancelled);

        // Its last cells may still be running. The caller polls for the end, also without a world.
        REQUIRE(f.updateUntil([&] { return !progress().running; }));
        CHECK(progress().cancelled);
        CHECK(createOther());
    }
}
