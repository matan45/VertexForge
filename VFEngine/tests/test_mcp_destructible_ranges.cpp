#include <doctest.h>
#include <ostream> // doctest stringifies std::string_view and nlohmann::json through operator<<

#include "protocol/ArgReader.hpp"
#include "tools/ComponentBinding.hpp"
#include "tools/DestructionToolSupport.hpp"
#include "tools/SettingsTable.hpp"

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <asset/AssetRef.hpp>
#include <components/Components.hpp>
#include <data/EntityConversion.hpp>
#include <data/EntityHandle.hpp>
#include <events/EventDispatcher.hpp>
#include <events/destruction/DestructionEvents.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/project/ProjectEvents.hpp>
#include <events/scene/ComponentPhysicsLightEvents.hpp>
#include <events/scene/SceneSettingsEvents.hpp>
#include <impl/components/PhysicsComponentService.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <serialization/SceneSerialization.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

// VK-1844: the Destructible binding accepts exactly the ranges of destructiontool::destructibleTable, so every value an
// agent can set must come back unchanged from scene_save + scene_load; otherwise component_get after the reload reports
// a value the agent never set. Every field is driven to both ends through strictPatch and the real component service,
// saved and loaded through SceneSerialization and read back through the service. Then, through the binding: one step
// past every bound is refused, and a value the scene holds outside a range passes back unchanged and is restored by an
// undo.

namespace
{
    namespace fs = std::filesystem;
    namespace env = mcp::tools::env;
    namespace destructiontool = mcp::tools::destructiontool;
    using json = nlohmann::json;
    using Data = destructiontool::DestructibleData;
    using Field = env::FieldDesc<Data>;

    enum class Bound
    {
        Min,
        Max
    };

    const char* boundName(Bound bound)
    {
        return bound == Bound::Min ? "min" : "max";
    }

    // An asset field's two ends: none, and a file of the project.
    std::string assetFor(const Field& field)
    {
        return "assets/some" + std::string(field.pathExtension);
    }

    // The component service over the real registry, in a project with one file per asset field's extension.
    struct Project
    {
        fs::path root;
        services::PhysicsComponentService service{nullptr};

        Project()
        {
            const fs::path directory = fs::temp_directory_path() / "vf_mcp_destructible_ranges";
            std::error_code ec;
            fs::remove_all(directory, ec);
            fs::create_directories(directory / "assets");
            root = fs::weakly_canonical(directory);
            asset::AssetDatabase::instance().clear();

            auto& d = events::EventDispatcher::instance();
            d.clear();
            service.registerEventHandlers(d);
            d.registerQueryHandler<events::editor::IsPlayModeQuery>([](const events::editor::IsPlayModeQuery&) { return false; });
            d.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
                [](const events::scene::IsSceneLoadPendingQuery&) { return false; });
            d.registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [this](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    config::ProjectConfig config;
                    config.projectName = "McpDestructibleRanges";
                    config.workingDirectory = root.string();
                    return config;
                });
            d.registerQueryHandler<events::destruction::GetHealthQuery>(
                [](const events::destruction::GetHealthQuery& query)
                { return scene::Entity(services::internal::fromHandle(query.entity))
                             .getComponent<components::DestructibleComponent>().currentHealth; });
            d.registerQueryHandler<events::destruction::IsDestroyedQuery>(
                [](const events::destruction::IsDestroyedQuery&) { return false; });

            for (const Field& field : destructiontool::destructibleTable().fields)
            {
                if (field.kind == env::FieldKind::String)
                {
                    addFile(root / assetFor(field));
                }
            }
        }

        ~Project()
        {
            events::EventDispatcher::instance().clear();
            asset::AssetDatabase::instance().clear();
            std::error_code ec;
            fs::remove_all(root, ec);
        }

        Project(const Project&) = delete;
        Project& operator=(const Project&) = delete;

        // Its .vfmeta makes a .vfMesh a fracture mesh of ten pieces.
        static asset::AssetRef addFile(const fs::path& path)
        {
            std::ofstream(path, std::ios::binary | std::ios::trunc) << "asset";
            if (path.extension() == ".vfMesh")
            {
                asset::AssetMetadata metadata;
                metadata.guid = asset::AssetGUID::generate();
                metadata.type = resource::AssetType::Mesh;
                metadata.fractureData.emplace().fragmentCount = 10;
                REQUIRE(asset::AssetMetadataSerializer::save(metadata, asset::AssetMetadataSerializer::getMetaPath(path)));
            }
            const asset::AssetRef ref = asset::AssetRef::fromPath(path.string());
            REQUIRE(ref.isValid());
            return ref;
        }
    };

    // A SceneGraphSystem leaves its root in the shared registry when it goes, so each scene clears what a case put on it.
    struct Scene
    {
        scene::SceneGraphSystem graph;

        ~Scene() { graph.clearScene(); }

        services::EntityHandle root() { return services::internal::toHandle(graph.GetRoot().getHandle()); }
        components::DestructibleComponent& component()
        {
            return graph.GetRoot().getComponent<components::DestructibleComponent>();
        }
    };

    // The bound in the form FieldDesc::get reports it, which is also the form strictPatch takes back.
    json boundValue(const Field& field, Bound bound)
    {
        const bool isMax = bound == Bound::Max;
        switch (field.kind)
        {
        case env::FieldKind::Float:
            return env::floatJson(static_cast<float>(isMax ? field.max : field.min));
        case env::FieldKind::UInt:
            return static_cast<uint32_t>(isMax ? field.max : field.min);
        case env::FieldKind::Enum:
            return std::string(isMax ? field.enumNames.back() : field.enumNames.front());
        case env::FieldKind::String:
            return isMax ? assetFor(field) : std::string();
        default:
            throw std::logic_error("the Destructible table holds float, uint, enum and asset fields only");
        }
    }

    // Values a patch must refuse: one step past each bound, an unknown name, a file of the wrong kind or of nowhere.
    std::vector<json> outsideValues(const Field& field)
    {
        switch (field.kind)
        {
        case env::FieldKind::Float:
        {
            const float min = static_cast<float>(field.min);
            const float max = static_cast<float>(field.max);
            const float below = min == 0.0f ? -1.0e-6f : std::nextafter(min, -std::numeric_limits<float>::infinity());
            return {env::floatJson(below), env::floatJson(std::nextafter(max, std::numeric_limits<float>::infinity()))};
        }
        case env::FieldKind::UInt:
            return {json(static_cast<int64_t>(field.min) - 1), json(static_cast<int64_t>(field.max) + 1), json(1.5)};
        case env::FieldKind::Enum:
            return {json("Sometimes"), json(0)};
        case env::FieldKind::String:
            return {json("assets/some.vfWorld"), json("assets/none" + std::string(field.pathExtension)), json(1)};
        default:
            throw std::logic_error("the Destructible table holds float, uint, enum and asset fields only");
        }
    }

    json readJson(const fs::path& path)
    {
        std::ifstream file(path);
        REQUIRE(file.is_open());
        json value;
        file >> value;
        return value;
    }
}

TEST_SUITE("McpDestructibleRanges")
{
    TEST_CASE("VK-1844: every bound of the Destructible table survives a scene round trip")
    {
        const Project project;
        const env::SectionTable<Data>& table = destructiontool::destructibleTable();
        for (const Bound bound : {Bound::Min, Bound::Max})
        {
            INFO("every field at its " << std::string(boundName(bound)));
            json patch = json::object();
            for (const Field& field : table.fields)
            {
                patch[std::string(field.key)] = boundValue(field, bound);
            }
            const Data data = env::strictPatch(table, Data{}, patch, "data");
            for (const Field& field : table.fields)
            {
                INFO(std::string(field.key));
                CHECK(field.get(data) == boundValue(field, bound));
            }

            const fs::path scenePath = project.root / (std::string("Destructible_") + boundName(bound) + ".vfScene");
            {
                Scene source;
                events::scene::SetDestructibleDataCommand command; // adds the component
                command.entity = source.root();
                command.data = data;
                REQUIRE(events::EventDispatcher::instance().execute(command));
                REQUIRE(serialization::SceneSerialization::saveScene(source.graph, scenePath.string()));
            }

            // A field added to the serializer must go into the table too. An asset is saved twice: its GUID under the
            // field's key, its path under "<key>Path".
            const json saved = readJson(scenePath).at("root").at("components").at("destructible");
            for (auto it = saved.begin(); it != saved.end(); ++it)
            {
                std::string key = it.key();
                if (key.ends_with("Path") && saved.contains(key.substr(0, key.size() - 4)))
                {
                    key.resize(key.size() - 4);
                }
                INFO("saved key " << it.key());
                CHECK(patch.contains(key));
            }

            Scene loaded;
            REQUIRE(serialization::SceneSerialization::loadSceneInto(scenePath.string(), loaded.graph));
            const std::optional<Data> reloaded = destructiontool::destructibleData(loaded.root());
            REQUIRE(reloaded.has_value());
            for (const Field& field : table.fields)
            {
                INFO(std::string(field.key));
                CHECK(field.get(*reloaded) == boundValue(field, bound));
            }
            CHECK(loaded.component().currentHealth == data.maxHealth);
        }
    }

    TEST_CASE("VK-1844: the Destructible binding accepts every bound and refuses one step past it")
    {
        const Project project;
        Scene scene;
        scene.graph.GetRoot().addOrReplaceComponent<components::DestructibleComponent>();
        const mcp::tools::ComponentBinding binding = mcp::tools::makeDestructibleBinding();
        // In table order, so maxHealth is at its maximum when destructionThreshold gets there.
        for (const Field& field : destructiontool::destructibleTable().fields)
        {
            const std::string key(field.key);
            std::vector<json> accepted{boundValue(field, Bound::Min), boundValue(field, Bound::Max)};
            for (const std::string_view name : field.enumNames)
            {
                accepted.push_back(std::string(name));
            }
            for (const json& value : accepted)
            {
                INFO(key << " = " << value.dump());
                const std::optional<json> written = binding.patch(scene.root(), json{{key, value}});
                REQUIRE(written.has_value());
                CHECK(written->at(key) == value);
            }
            for (const json& value : outsideValues(field))
            {
                INFO(key << " = " << value.dump());
                CHECK_THROWS_AS(binding.patch(scene.root(), json{{key, value}}), mcp::ArgError);
            }
        }
        CHECK_THROWS_AS(binding.patch(scene.root(), json{{"maxHealth", 50}}), mcp::ArgError); // the threshold is 10000
    }

    TEST_CASE("VK-1844: values a scene holds outside the ranges pass back, and an undo restores them")
    {
        const Project project;
        Scene scene;
        auto& component = scene.graph.GetRoot().addOrReplaceComponent<components::DestructibleComponent>();
        const mcp::tools::ComponentBinding binding = mcp::tools::makeDestructibleBinding();
        const fs::path elsewhere = fs::temp_directory_path() / "vf_mcp_destructible_elsewhere";
        fs::create_directories(elsewhere);

        SUBCASE("ranges and an asset outside the project")
        {
            component.maxHealth = 50000.0f;
            component.maxFragments = 5000;
            component.fragmentLifetime = 0.0f;
            component.propagationDamage = -5.0f; // heals
            component.onDestroyVFX = Project::addFile(elsewhere / "glow.vfVFX");
            const asset::AssetRef glow = component.onDestroyVFX;

            const std::optional<json> reported = binding.get(scene.root());
            REQUIRE(reported.has_value());
            CHECK(reported->at("maxHealth") == 50000.0);
            CHECK(reported->at("maxFragments") == 5000);
            const json writable = mcp::tools::withoutReadOnlyFields(binding, *reported);

            // Passed back with one change: the stored values stay.
            json changed = writable;
            changed["decalHalfExtents"] = 2.0;
            REQUIRE(binding.patch(scene.root(), changed).has_value());
            CHECK(component.decalHalfExtents == 2.0f);
            CHECK(component.maxHealth == 50000.0f);
            CHECK(component.maxFragments == 5000);
            CHECK((component.onDestroyVFX == glow));

            // New ones like them are refused.
            CHECK_THROWS_AS(binding.patch(scene.root(), json{{"maxHealth", 40000}}), mcp::ArgError);
            CHECK_THROWS_AS(binding.patch(scene.root(), json{{"fragmentLifetime", 0.5}}), mcp::ArgError);

            REQUIRE(binding.patch(scene.root(), json{{"maxHealth", 10}, {"maxFragments", 1}, {"fragmentLifetime", 2},
                                                     {"propagationDamage", 1}, {"onDestroyVFX", ""}}).has_value());
            CHECK_FALSE(component.onDestroyVFX.isValid());
            REQUIRE(binding.restore(scene.root(), writable).has_value());
            CHECK(component.maxHealth == 50000.0f);
            CHECK(component.maxFragments == 5000);
            CHECK(component.fragmentLifetime == 0.0f);
            CHECK(component.propagationDamage == -5.0f);
            CHECK(component.decalHalfExtents == 0.3f);
            CHECK((component.onDestroyVFX == glow));
        }
        SUBCASE("a threshold above maxHealth blocks other edits until one of them is fixed")
        {
            component.destructionThreshold = 200.0f; // maxHealth is 100
            const std::optional<json> reported = binding.get(scene.root());
            REQUIRE(reported.has_value());
            const json writable = mcp::tools::withoutReadOnlyFields(binding, *reported);
            CHECK_NOTHROW(binding.patch(scene.root(), writable));
            CHECK_THROWS_AS(binding.patch(scene.root(), json{{"decalHalfExtents", 1}}), mcp::ArgError);

            REQUIRE(binding.patch(scene.root(), json{{"decalHalfExtents", 1}, {"destructionThreshold", 20}}).has_value());
            CHECK(component.destructionThreshold == 20.0f);
            REQUIRE(binding.restore(scene.root(), writable).has_value());
            CHECK(component.destructionThreshold == 200.0f);
        }
        SUBCASE("an undo brings a fracture mesh back; the limit beside it stays all the time")
        {
            component.fractureAssetRef = Project::addFile(project.root / "assets/crate.vfMesh");
            component.maxFragments = 4;
            const json before = mcp::tools::withoutReadOnlyFields(binding, binding.get(scene.root()).value());
            REQUIRE(binding.patch(scene.root(), json{{"fractureAssetRef", ""}}).has_value());
            CHECK(component.maxFragments == 4);
            REQUIRE(binding.restore(scene.root(), before).has_value());
            CHECK(component.fractureAssetRef.isValid());
            CHECK(component.maxFragments == 4);
        }
        std::error_code ec;
        fs::remove_all(elsewhere, ec);
    }
}
