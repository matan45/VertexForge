#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include <algorithm>

// VK-1950: Play may start while sectors still load or unload. Play then has none of their entities at first, and Stop goes
// on where Play interrupted it.

using namespace world_test;
using world::SectorState;

namespace
{
    const glm::vec3 farAway(-5000.0f, 0.0f, 0.0f);

    // More entities than one frame spawns or destroys, all in `home`.
    struct CrowdFixture : OwnershipFixture
    {
        static constexpr int crowdSize = 40;
        Uuids crowd;

        explicit CrowdFixture(const char* directory) : OwnershipFixture(directory)
        {
            createWorld();
            for (int i = 0; i < crowdSize; ++i)
                crowd.push_back(uuidOf(createEntity("Rock", homePosition + glm::vec3(i * 0.5f, 0.0f, 0.0f))));
            REQUIRE(save());
        }

        std::ptrdiff_t living() const { return std::ranges::count_if(crowd, [](uint64_t uuid) { return alive(uuid); }); }
    };
}

TEST_SUITE("WorldPlayTransition")
{
    TEST_CASE("VK-1889: what the edited world noted for Play means nothing to the next scene's world")
    {
        OwnershipFixture f("VertexForge_VK1889_OtherScene");
        f.createWorld();
        REQUIRE(f.save());
        f.reopen();
        f.createEntity("Unsaved", homePosition);
        f.updateFrames(1);
        f.play();
        f.stop();
        REQUIRE(f.fileStatus().unsavedEntities == 1);

        REQUIRE(f.persistence.newScene());
        const std::string other = f.writeOtherWorld();
        f.createEntity("Own", originPosition);
        REQUIRE(f.worldService.loadWorld(other));
        f.updateFrames(5);
        CHECK(f.fileStatus().unsavedEntities == 1); // its own
    }

    TEST_CASE("VK-1950: Stop finishes an unload that Play interrupted")
    {
        CrowdFixture f("VertexForge_VK1950_PlayWhileUnloading");
        const uint64_t stone = f.uuidOf(f.createEntity("Stone", originPosition));
        REQUIRE(f.save());
        REQUIRE(f.worldService.unloadSector(0, home));
        f.updateFrames(1);
        const auto left = f.living();
        REQUIRE(left > 0);
        REQUIRE(left < f.crowdSize);

        f.lookFrom(farAway);
        f.play();
        CHECK(f.living() == 0);
        f.updateFrames(3);
        f.stop();
        REQUIRE(f.updateUntil([&] { return !f.isLoading(); }));
        CHECK(f.living() == 0);
        CHECK(f.stateOf(home) == SectorState::Unloaded);
        CHECK(f.liveRoots() == Uuids{stone});

        // A second Play has nothing to finish.
        f.play();
        f.stop();
        f.updateFrames(3);
        CHECK(f.liveRoots() == Uuids{stone});

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == sorted(f.crowd));
        REQUIRE(f.loadAndWait(home));
        CHECK(f.living() == f.crowdSize);
    }

    TEST_CASE("VK-1950: Stop finishes a load that Play interrupted")
    {
        CrowdFixture f("VertexForge_VK1950_PlayWhileLoading");
        f.open(f.scenePath());
        float editedX = homePosition.x;
        SUBCASE("before the file was read") {}
        SUBCASE("while the entities spawn")
        {
            REQUIRE(f.updateUntil([&] { return f.living() > 0; }));
            REQUIRE(f.living() < f.crowdSize);
            REQUIRE(f.alive(f.crowd.front()));
            editedX += 7.0f;
            f.moveTo(f.live(f.crowd.front()), glm::vec3(editedX, 0.0f, homePosition.z));
        }
        REQUIRE(f.stateOf(home) == SectorState::Loading);

        f.lookFrom(farAway);
        f.play();
        CHECK(f.living() == 0); // nothing is near the camera
        f.updateFrames(3);
        CHECK(f.living() == 0);
        f.stop();
        REQUIRE(f.updateUntil([&] { return !f.isLoading(); }));
        CHECK(f.isLoaded(home));
        CHECK(f.liveRoots() == sorted(f.crowd));
        CHECK(f.positionX(f.crowd.front()) == doctest::Approx(editedX));

        REQUIRE(f.save());
        CHECK(f.savedRoots().empty());
        CHECK(f.savedUUIDs(home) == sorted(f.crowd));
        CHECK(f.savedPositionX(f.sectorFile(home), f.crowd.front()) == doctest::Approx(editedX));
        f.reopen();
        CHECK(f.living() == f.crowdSize);
    }

    TEST_CASE("VK-1950: Stop opens the scene's sectors when it has to read the files")
    {
        CrowdFixture f("VertexForge_VK1950_StopFromFiles");
        f.play();
        f.updateFrames(3);
        // As when the snapshot cannot be restored: the scene file comes back, without the entities of the sectors.
        f.setMode(services::EditorMode::Play, services::EditorMode::Edit);
        f.open(f.scenePath());
        REQUIRE(f.updateUntil([&] { return !f.isLoading(); }));
        CHECK(f.isLoaded(home));
        CHECK(f.living() == f.crowdSize);
    }
}
