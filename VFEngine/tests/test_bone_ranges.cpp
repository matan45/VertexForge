#include <doctest.h>

#include <render/gpudriven/GPUDrivenTypes.hpp>
#include <render/gpudriven/scene/BoneRangeTable.hpp>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// Found with VK-1944: a destroyed entity kept its bones for ever, so after enough spawns no character was animated any
// more. Its range must come back, but not while a submitted frame may still read it. BoneMatrixManager needs a
// core::Device, so the order of its calls is checked as source text.

namespace
{
    using render::gpudriven::AnimatedObjectBoneData;
    using render::gpudriven::BoneRangeTable;
    using render::gpudriven::MAX_BONES_PER_OBJECT;

    // One scene, updated the way GPUDrivenRenderer::updateScene does it.
    struct Scene
    {
        BoneRangeTable ranges;
        entt::registry registry;

        explicit Scene(uint32_t capacity) { ranges.reset(capacity); }

        void endUpdate()
        {
            ranges.onSceneUpdate([this](entt::entity entity) { return registry.valid(entity); });
        }

        // The entity's offset, or -1.
        int64_t place(entt::entity entity, uint32_t boneCount)
        {
            const AnimatedObjectBoneData* data = ranges.allocate(entity, boneCount);
            return data ? static_cast<int64_t>(data->boneMatrixOffset) : -1;
        }
    };

    std::string compactSource(const char* fileName)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / "graphics" / "render" / "gpudriven" / fileName;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("BoneRanges")
{
    TEST_CASE("an entity keeps its range while its bone count stays the same")
    {
        Scene scene(1000);
        const entt::entity first = scene.registry.create();
        const entt::entity second = scene.registry.create();
        for (int update = 0; update < 10; ++update)
        {
            CHECK(scene.place(first, 60) == 0);
            CHECK(scene.place(second, 40) == 60);
            scene.endUpdate();
        }
        REQUIRE(scene.ranges.find(second));
        CHECK(scene.ranges.find(second)->boneCount == 40);
        CHECK_FALSE(scene.ranges.find(scene.registry.create()));
    }

    TEST_CASE("the range of a destroyed entity is given out again only after three more updates")
    {
        REQUIRE(core::MAX_FRAMES_IN_FLIGHT == 2);
        Scene scene(100); // room for one
        const entt::entity soldier = scene.registry.create();
        REQUIRE(scene.place(soldier, 100) == 0);
        scene.endUpdate();

        scene.registry.destroy(soldier);
        const entt::entity next = scene.registry.create();
        REQUIRE(next != soldier); // the same index with another version
        // The list of this update may still name the soldier.
        CHECK(scene.ranges.find(soldier));
        CHECK(scene.place(next, 100) == -1);
        scene.endUpdate();
        CHECK_FALSE(scene.ranges.find(soldier));

        for (int update = 0; update < 3; ++update)
        {
            CAPTURE(update);
            CHECK(scene.place(next, 100) == -1);
            scene.endUpdate();
        }
        CHECK(scene.place(next, 100) == 0);
    }

    TEST_CASE("the old range of an entity whose bone count changed is held back too")
    {
        Scene scene(100);
        const entt::entity entity = scene.registry.create();
        const entt::entity other = scene.registry.create();
        REQUIRE(scene.place(entity, 60) == 0);
        scene.endUpdate();

        CHECK(scene.place(entity, 40) == 60); // behind the old range
        for (int update = 0; update < 3; ++update)
        {
            CAPTURE(update);
            CHECK(scene.place(other, 60) == -1);
            scene.endUpdate();
        }
        CHECK(scene.place(other, 60) == 0);
        CHECK(scene.place(entity, 40) == 60);
    }

    TEST_CASE("a count that is not allowed takes the range away")
    {
        Scene scene(1000);
        const entt::entity entity = scene.registry.create();
        REQUIRE(scene.place(entity, MAX_BONES_PER_OBJECT) == 0);
        CHECK(scene.place(entity, MAX_BONES_PER_OBJECT + 1) == -1);
        CHECK_FALSE(scene.ranges.find(entity)); // its meshes would read the bones of others
        CHECK(scene.place(entity, 0) == -1);
        CHECK(scene.place(entity, 1) == MAX_BONES_PER_OBJECT);
    }

    TEST_CASE("spawning for ever needs no more than the entities of a few updates")
    {
        // Four characters are alive at a time and one is replaced in every update. The four of this update, the one the
        // list may still name, and three that are held back.
        Scene scene(8 * 60);
        std::vector<entt::entity> alive;
        for (int i = 0; i < 4; ++i) alive.push_back(scene.registry.create());

        for (int update = 0; update < 1000; ++update)
        {
            scene.registry.destroy(alive.front());
            alive.erase(alive.begin());
            alive.push_back(scene.registry.create());

            std::unordered_set<int64_t> offsets;
            for (const entt::entity entity : alive)
            {
                const int64_t offset = scene.place(entity, 60);
                CAPTURE(update);
                REQUIRE(offset >= 0);
                offsets.insert(offset);
            }
            REQUIRE(offsets.size() == 4);
            scene.endUpdate();
        }
    }

    TEST_CASE("reset forgets every range, the held ones too")
    {
        Scene scene(100);
        const entt::entity entity = scene.registry.create();
        REQUIRE(scene.place(entity, 100) == 0);
        scene.registry.destroy(entity);
        scene.endUpdate();

        scene.ranges.reset(100);
        const entt::entity next = scene.registry.create();
        CHECK(scene.place(next, 60) == 0);
        for (int update = 0; update < 5; ++update) scene.endUpdate();
        CHECK(scene.place(scene.registry.create(), 60) == -1); // the held range did not come back into the new pool
    }

    TEST_CASE("the renderer updates the table once per scene update, after the offsets were read")
    {
        const std::string scene = compactSource("GPUDrivenRendererScene.cpp");
        const size_t poses = scene.find("boneOffsetResolver=updateAnimationBones();");
        const size_t objects = scene.find("mergedBuffer->updateObjects(opaqueObjects,resolvers);");
        const size_t update = scene.find("boneMatrixManager->onSceneUpdate(");
        REQUIRE(poses != std::string::npos);
        REQUIRE(objects != std::string::npos);
        REQUIRE(update != std::string::npos);
        CHECK(poses < objects);
        CHECK(objects < update);
        CHECK(scene.find("boneMatrixManager->onSceneUpdate(", update + 1) == std::string::npos);

        // Moving a range that submitted frames read is what the removed defragmentation did.
        CHECK(compactSource("scene/BoneMatrixManager.cpp").find("memmove") == std::string::npos);
    }
}
