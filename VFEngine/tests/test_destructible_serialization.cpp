#include <doctest.h>

#include <components/Components.hpp>
#include <scene/Entity.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/SceneSerialization.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>

// VK-1954, VK-1958: what a scene, prefab or sector file from before may still say about a Destructible. The round trip
// of today's fields is in test_prefab_components.

namespace
{
    using nlohmann::json;
    using serialization::SceneSerialization;

    // A Destructible read from a file that holds exactly `destructible`, and what is saved of it again.
    struct Loaded
    {
        components::DestructibleComponent component;
        json saved;
    };

    Loaded load(const json& destructible)
    {
        scene::SceneGraphSystem graph;
        scene::Entity source("Source");
        json entityJson = SceneSerialization::serializeEntity(source);
        entityJson["components"]["destructible"] = destructible;

        scene::Entity entity("Loaded");
        std::size_t entitiesLoaded = 0;
        serialization::DeserializeEntityContext context{graph, false, nullptr, entitiesLoaded, 1, {}};
        SceneSerialization::deserializeEntity(entityJson, entity, context);
        REQUIRE(entity.hasComponent<components::DestructibleComponent>());

        Loaded loaded;
        loaded.component = entity.getComponent<components::DestructibleComponent>();
        loaded.saved = SceneSerialization::serializeEntity(entity).at("components").at("destructible");
        graph.removeEntity(source);
        graph.removeEntity(entity);
        return loaded;
    }
}

TEST_SUITE("DestructibleSerialization")
{
    TEST_CASE("VK-1954: a scene that still names a mode loads, and the mode is not saved again")
    {
        const Loaded loaded = load({{"mode", 1}, {"damageFilter", 4}, {"maxHealth", 70.0f}});
        CHECK((loaded.component.damageFilter == components::DamageType::Collision));
        CHECK(loaded.component.maxHealth == 70.0f);
        CHECK(loaded.component.currentHealth == 70.0f);
        CHECK_FALSE(loaded.saved.contains("mode"));
        CHECK(loaded.saved.at("damageFilter") == 4);
    }

    TEST_CASE("VK-1954: a filter this engine does not know is Any")
    {
        for (const int number : {-1, 5, 257, 300}) // the last two were Explosive and nothing, cut to a byte
        {
            CAPTURE(number);
            const Loaded loaded = load({{"damageFilter", number}});
            CHECK((loaded.component.damageFilter == components::DamageType::Any));
        }
    }

    TEST_CASE("VK-1958: the number of pieces a scene copied from its fracture mesh is no limit")
    {
        const Loaded loaded = load({{"fragmentCount", 3}});
        CHECK(loaded.component.maxFragments == 0);
        CHECK_FALSE(loaded.saved.contains("fragmentCount"));
        CHECK(loaded.saved.at("maxFragments") == 0);

        CHECK(load({{"maxFragments", 3}}).component.maxFragments == 3);
    }
}
