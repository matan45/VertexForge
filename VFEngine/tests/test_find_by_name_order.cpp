#include <doctest.h>

#include "test_play_scene_fixture.hpp"

#include <scene/HierarchyOrder.hpp>

// VK-1963: the children of a copy keep their names, and Entity::findByName gave the copy's child. Now the topmost entity
// in the hierarchy comes first, which is also the same one after every load.

using namespace world_test;

namespace
{
    // Other tests leave free indices, which come back in any order. With all of them taken, a new entity gets the index
    // that was freed last, or one above all others.
    struct TakenIndices
    {
        std::vector<entt::entity> taken;

        TakenIndices()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const auto& entities = registry.storage<entt::entity>();
            taken.resize(entities.size() - entities.free_list());
            registry.create(taken.begin(), taken.end());
        }
        ~TakenIndices() { scene::EntityRegistry::getRegistry().destroy(taken.begin(), taken.end()); }
    };

    struct NamesFixture : PlaySceneFixture
    {
        const TakenIndices takenIndices;

        explicit NamesFixture(const char* directory) : PlaySceneFixture(directory) { REQUIRE(persistence.newScene()); }

        services::EntityHandle add(const std::string& name, std::optional<services::EntityHandle> parent = std::nullopt)
        {
            return createEntity(name, glm::vec3(0.0f), parent);
        }

        // What a script gets from Entity::findAll. findByName takes the first.
        static std::vector<services::EntityHandle> find(const std::string& name)
        {
            events::scene::FindEntitiesByNameQuery query;
            query.name = name;
            return dispatcher().query(query);
        }

        // The names of the parents, in the order in which the entities are found.
        static std::string owners(const std::string& name)
        {
            std::string text;
            for (const auto found : find(name))
                text += scene::Entity(raw(found)).getParent().getName() + " ";
            return text;
        }

        bool reorder(services::EntityHandle entity, services::EntityHandle parent, int place)
        {
            events::scene::ReorderEntityCommand command;
            command.entity = entity;
            command.newParent = parent;
            command.insertIndex = place;
            return dispatcher().execute(command);
        }

        services::EntityHandle root() { return services::internal::toHandle(sceneGraph->GetRoot().getHandle()); }
        static uint32_t indexOf(services::EntityHandle entity) { return entt::to_entity(raw(entity)); }
    };
}

TEST_SUITE("FindByNameOrder")
{
    TEST_CASE("VK-1963: an original is found before its copies")
    {
        NamesFixture f("VertexForge_VK1963_Original");
        const auto early = f.add("Early");
        const auto alsoEarly = f.add("AlsoEarly");
        const auto hud = f.add("Hud");
        const auto bar = f.add("HealthBar", hud);
        // The copy takes the indices of these, which are lower than the original's.
        REQUIRE(f.deleteEntity(early));
        REQUIRE(f.deleteEntity(alsoEarly));

        REQUIRE(f.hierarchy.duplicateEntity(hud).isValid());
        auto found = f.find("HealthBar");
        REQUIRE(found.size() == 2);
        CHECK(found.front() == bar);
        REQUIRE(f.indexOf(found.back()) < f.indexOf(bar));

        events::scene::CopyEntityToJsonQuery copy;
        copy.entity = hud;
        f.instantiate(f.dispatcher().query(copy)); // a paste
        found = f.find("HealthBar");
        REQUIRE(found.size() == 3);
        CHECK(found.front() == bar);
    }

    TEST_CASE("VK-1963: the same one is found after each load, and after Stop")
    {
        NamesFixture f("VertexForge_VK1963_SameAfterLoad");
        for (const char* house : {"First", "Second", "Third"})
            f.add("Door", f.add(house));
        const std::string expected = "First Second Third ";
        CHECK(f.owners("Door") == expected);

        const std::string path = (f.project / "Names.vfScene").string();
        REQUIRE(f.persistence.saveScene(path));
        for (int load = 0; load < 3; ++load)
        {
            CAPTURE(load);
            f.open(path);
            CHECK(f.owners("Door") == expected);
        }
        for (int run = 0; run < 2; ++run)
        {
            CAPTURE(run);
            f.play();
            CHECK(f.owners("Door") == expected);
            f.stop();
            CHECK(f.owners("Door") == expected);
        }
    }

    TEST_CASE("VK-1963: after a move in the hierarchy the topmost one is found first")
    {
        NamesFixture f("VertexForge_VK1963_Move");
        const auto first = f.add("First");
        f.add("Door", first);
        const auto second = f.add("Second");
        const auto inSecond = f.add("Door", second);
        CHECK(f.owners("Door") == "First Second ");

        REQUIRE(f.reorder(second, f.root(), 0));
        CHECK(f.owners("Door") == "Second First ");

        // A parent before what is below it, also when it was made later.
        const auto porch = f.add("Door");
        REQUIRE(f.reorder(second, porch, 0));
        REQUIRE(f.reorder(porch, f.root(), 0));
        const auto found = f.find("Door");
        REQUIRE(found.size() == 3);
        CHECK(found[0] == porch);
        CHECK(found[1] == inSecond);
    }

    TEST_CASE("VK-1963: what is below no scene root comes last, and many equal names keep their order")
    {
        scene::EntityRegistry::init();
        const TakenIndices takenIndices;
        const entt::entity beforeScene = scene::EntityRegistry::getRegistry().create();
        const entt::entity alsoBeforeScene = scene::EntityRegistry::getRegistry().create();
        NamesFixture f("VertexForge_VK1963_Many");
        f.registry().destroy(beforeScene);
        f.registry().destroy(alsoBeforeScene);
        const scene::Entity lone("Unit"); // these take the two indices
        const scene::Entity otherLone("Unit");
        REQUIRE(entt::to_entity(lone.getHandle()) < f.indexOf(f.root()));
        REQUIRE(entt::to_entity(otherLone.getHandle()) < f.indexOf(f.root()));
        std::vector<entt::entity> expected;
        for (const char* army : {"Red", "Blue"})
        {
            const auto camp = f.add(army);
            for (int unit = 0; unit < 300; ++unit)
                expected.push_back(f.raw(f.add("Unit", camp)));
        }
        const bool loneFirst = entt::to_entity(lone.getHandle()) < entt::to_entity(otherLone.getHandle());
        expected.push_back((loneFirst ? lone : otherLone).getHandle());
        expected.push_back((loneFirst ? otherLone : lone).getHandle());

        std::vector<entt::entity> found;
        for (const scene::Entity& entity : f.sceneGraph->findAllEntitiesByName("Unit"))
            found.push_back(entity.getHandle());
        CHECK((found == expected));

        // Whatever order they come in.
        std::ranges::reverse(found);
        scene::sortByHierarchy(f.registry(), found, f.sceneGraph->GetRoot().getHandle());
        CHECK((found == expected));

        f.registry().destroy(lone.getHandle());
        f.registry().destroy(otherLone.getHandle());
    }
}
