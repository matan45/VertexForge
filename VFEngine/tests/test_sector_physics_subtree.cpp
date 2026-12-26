#include <doctest.h>
#include <impl/world/SectorPhysicsSubtree.hpp>
#include <components/Components.hpp>
#include <entt/entt.hpp>

#include <vector>

// VK-1746: which entities of a streamed sector payload get a physics body. The post-load callback fires
// for the payload root only; the body creation (and the unload removal) walk this list.

namespace
{
    void addChild(entt::registry& registry, entt::entity parent, entt::entity child)
    {
        registry.get_or_emplace<components::ChildrenComponent>(parent).children.push_back(child);
    }
}

TEST_SUITE("SectorPhysicsSubtree")
{
    TEST_CASE("a root with two collider children gives three bodies, parent first")
    {
        entt::registry registry;
        const entt::entity root = registry.create();
        const entt::entity chunkA = registry.create();
        const entt::entity chunkB = registry.create();
        registry.emplace<components::RigidBodyComponent>(root);
        registry.emplace<components::ColliderComponent>(chunkA);
        registry.emplace<components::ColliderComponent>(chunkB);
        addChild(registry, root, chunkA);
        addChild(registry, root, chunkB);

        const std::vector<entt::entity> bodies = services::collectSectorPhysicsBodyEntities(registry, root);
        CHECK(bodies == std::vector<entt::entity>{root, chunkA, chunkB});
    }

    TEST_CASE("a road root without physics still yields its collider chunks")
    {
        entt::registry registry;
        const entt::entity road = registry.create();
        std::vector<entt::entity> chunks;
        for (int i = 0; i < 3; ++i)
        {
            const entt::entity chunk = registry.create();
            registry.emplace<components::ColliderComponent>(chunk);
            addChild(registry, road, chunk);
            chunks.push_back(chunk);
        }

        CHECK(services::collectSectorPhysicsBodyEntities(registry, road) == chunks);
    }

    TEST_CASE("grandchildren count, entities without physics do not, order is pre-order")
    {
        entt::registry registry;
        const entt::entity root = registry.create();
        const entt::entity plain = registry.create();       // no physics: a container
        const entt::entity grandchild = registry.create();  // collider under the container
        const entt::entity sibling = registry.create();     // rigid body after the container
        registry.emplace<components::ColliderComponent>(grandchild);
        registry.emplace<components::RigidBodyComponent>(sibling);
        addChild(registry, root, plain);
        addChild(registry, plain, grandchild);
        addChild(registry, root, sibling);

        CHECK(services::collectSectorPhysicsBodyEntities(registry, root) ==
              std::vector<entt::entity>{grandchild, sibling});
    }

    TEST_CASE("an invalid root or a destroyed child is skipped")
    {
        entt::registry registry;
        CHECK(services::collectSectorPhysicsBodyEntities(registry, entt::null).empty());

        const entt::entity root = registry.create();
        const entt::entity gone = registry.create();
        registry.emplace<components::ColliderComponent>(root);
        addChild(registry, root, gone);
        registry.destroy(gone);

        CHECK(services::collectSectorPhysicsBodyEntities(registry, root) == std::vector<entt::entity>{root});
    }
}
