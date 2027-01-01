#include <doctest.h>
#include <ostream> // doctest stringifies std::string_view through operator<<

#include "test_import_fixture.hpp"

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/DestructionToolSupport.hpp"
#include "undo/EntityIdRemap.hpp"

#include "asset/AssetDatabase.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "asset/AssetRef.hpp"
#include "asset/FractureInfo.hpp"
#include "data/DestructionStateData.hpp"
#include "data/UndoTypes.hpp"
#include "events/EventDispatcher.hpp"
#include "events/destruction/DestructionEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/project/ResourceEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/SceneSettingsEvents.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// VK-1844: the MCP destruction tools (destruction_fracture_mesh, destruction_damage, destruction_trigger,
// destruction_explode, destruction_get_state) and the "Destructible" binding of the component_* tools, against a fake
// engine: the components live in memory, a break only fills the spawn queue (as the real one does until its next
// update), the fracture meshes are files with a .vfmeta. destruction_fracture_mesh runs the real importer.

namespace
{
    namespace fs = std::filesystem;
    namespace dst = events::destruction;
    using json = nlohmann::json;
    using components::DamageType;
    using components::FragmentState;

    constexpr uint64_t kRootId = 1;
    constexpr uint64_t kCrate = 10;

    struct DispatcherScope
    {
        DispatcherScope() { clearAll(); }
        ~DispatcherScope() { clearAll(); }

        static void clearAll()
        {
            events::EventDispatcher::instance().clear();
            mcp::undo::EntityIdRemap::instance().clear();
            asset::AssetDatabase::instance().clear();
        }
    };

    fs::path makeTestDirectory(const char* name)
    {
        const fs::path directory = fs::temp_directory_path() / name;
        std::error_code ec;
        fs::remove_all(directory, ec);
        fs::create_directories(directory);
        return fs::weakly_canonical(directory);
    }

    services::EntityHandle handleOf(uint64_t id)
    {
        services::EntityHandle handle;
        handle.id = id;
        return handle;
    }

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    struct FakeEntity
    {
        std::string name;
        bool hasMesh = true;
        glm::vec3 position{0.0f};
        std::optional<services::DestructibleComponentData> destructible;
        float health = 0.0f;
        bool destroyed = false;
    };

    struct FakeDestructionEngine
    {
        fs::path assets;
        bool playMode = true;
        bool paused = false;
        bool loadPending = false;
        std::map<uint64_t, FakeEntity> entities;
        services::DestructionStateData state;
        std::vector<dst::ApplyDamageCommand> damages;
        std::vector<dst::TriggerDestructionCommand> triggers;
        std::vector<dst::ExplosionDamageCommand> explosions;
        std::vector<std::shared_ptr<services::IUndoableCommand>> undoStack;
        int writes = 0; // SetDestructibleDataCommand
        std::vector<std::string> importsStarted;
        std::vector<services::ImportResult> importsCompleted;

        FakeDestructionEngine()
        {
            // DebrisBudgetConfig, DestructionServiceImpl and DamagePropagationManager.
            state.budgets = {500, 5, 200, 100, 100, 64, 1.5f};
        }

        std::size_t actions() const { return damages.size() + triggers.size() + explosions.size(); }

        services::DestructibleComponentData& destructibleOf(uint64_t id)
        {
            REQUIRE(entities.contains(id));
            REQUIRE(entities.at(id).destructible.has_value());
            return *entities.at(id).destructible;
        }

        // A .vfMesh in the project; `pieces` of them make it a fracture mesh, 0 an intact one.
        asset::AssetRef addMesh(const std::string& relative, uint32_t pieces)
        {
            const fs::path path = assets / relative;
            fs::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary | std::ios::trunc) << "mesh";
            asset::AssetMetadata metadata;
            metadata.guid = asset::AssetGUID::generate();
            metadata.type = resource::AssetType::Mesh;
            if (pieces > 0)
            {
                metadata.fractureData.emplace().fragmentCount = pieces;
            }
            REQUIRE(asset::AssetMetadataSerializer::save(metadata,
                                                         asset::AssetMetadataSerializer::getMetaPath(path)));
            const asset::AssetRef ref = asset::AssetRef::fromPath(path.string());
            REQUIRE(ref.isValid());
            return ref;
        }

        // A crate of 100 health and 1 kg that breaks into ten pieces.
        services::DestructibleComponentData& addCrate(uint64_t id = kCrate)
        {
            FakeEntity& entity = entities[id];
            entity.name = "Crate";
            entity.position = glm::vec3(1.0f, 2.0f, 3.0f);
            entity.health = 100.0f;
            entity.destructible.emplace();
            entity.destructible->fractureAssetRef = addMesh("props/crate_fractured.vfMesh", 10);
            return *entity.destructible;
        }

        void breakEntity(uint64_t id)
        {
            const services::DestructibleComponentData& data = destructibleOf(id);
            uint32_t pieces = 0;
            if (data.fractureAssetRef.isValid())
            {
                // DestructionServiceImpl: all the mesh has, up to the limit unless that is 0 (VK-1958).
                const uint32_t inMesh = asset::fracturePieceCount(data.fractureAssetRef.resolve())
                                            .value_or(std::max(1u, data.maxFragments));
                pieces = data.maxFragments > 0 ? std::min(data.maxFragments, inMesh) : inMesh;
            }
            const uint32_t queued = std::min(pieces, state.budgets.maxQueuedSpawns - state.spawnQueueLength);
            state.spawnQueueLength += queued;
            state.droppedSpawns += pieces - queued;
            entities.erase(id);
        }

        void registerHandlers()
        {
            auto& d = events::EventDispatcher::instance();
            d.registerQueryHandler<events::editor::IsPlayModeQuery>(
                [this](const events::editor::IsPlayModeQuery&) { return playMode; });
            d.registerQueryHandler<events::editor::IsEditorPausedQuery>(
                [this](const events::editor::IsEditorPausedQuery&) { return paused; });
            d.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
                [this](const events::scene::IsSceneLoadPendingQuery&) { return loadPending; });
            d.registerQueryHandler<events::project::GetCurrentProjectQuery>(
                [this](const events::project::GetCurrentProjectQuery&) -> std::optional<config::ProjectConfig>
                {
                    config::ProjectConfig config;
                    config.projectName = "McpDestruction";
                    config.workingDirectory = assets.string();
                    return config;
                });

            d.registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return handleOf(kRootId); });
            d.registerQueryHandler<events::scene::GetEntityQuery>(
                [this](const events::scene::GetEntityQuery& query) -> std::optional<services::EntityData>
                {
                    const auto it = entities.find(query.entity.id);
                    if (it == entities.end())
                    {
                        return std::nullopt;
                    }
                    services::EntityData data;
                    data.handle = query.entity;
                    data.name = it->second.name;
                    data.worldTransform.position = it->second.position;
                    if (it->second.hasMesh)
                    {
                        data.components.push_back(services::ComponentTypeId::Mesh);
                    }
                    return data;
                });

            // The component, as PhysicsComponentService keeps it.
            d.registerCommandHandler<events::scene::AddDestructibleComponentCommand>(
                [this](const events::scene::AddDestructibleComponentCommand& command)
                {
                    const auto it = entities.find(command.entity.id);
                    if (it == entities.end() || it->second.destructible.has_value())
                    {
                        return false;
                    }
                    it->second.destructible.emplace();
                    it->second.health = 100.0f;
                    return true;
                });
            d.registerCommandHandler<events::scene::RemoveDestructibleComponentCommand>(
                [this](const events::scene::RemoveDestructibleComponentCommand& command)
                {
                    const auto it = entities.find(command.entity.id);
                    if (it == entities.end() || !it->second.destructible.has_value())
                    {
                        return false;
                    }
                    it->second.destructible.reset();
                    return true;
                });
            d.registerQueryHandler<events::scene::GetDestructibleDataQuery>(
                [this](const events::scene::GetDestructibleDataQuery& query)
                    -> std::optional<services::DestructibleComponentData>
                {
                    const auto it = entities.find(query.entity.id);
                    return it != entities.end() ? it->second.destructible : std::nullopt;
                });
            d.registerCommandHandler<events::scene::SetDestructibleDataCommand>(
                [this](const events::scene::SetDestructibleDataCommand& command)
                {
                    const auto it = entities.find(command.entity.id);
                    if (it == entities.end() || !it->second.destructible.has_value())
                    {
                        return false;
                    }
                    it->second.destructible = command.data;
                    it->second.health = command.data.maxHealth;
                    ++writes;
                    return true;
                });

            // The destruction service.
            d.registerQueryHandler<dst::GetHealthQuery>(
                [this](const dst::GetHealthQuery& query)
                {
                    const auto it = entities.find(query.entity.id);
                    return it != entities.end() ? it->second.health : 0.0f;
                });
            d.registerQueryHandler<dst::IsDestroyedQuery>(
                [this](const dst::IsDestroyedQuery& query)
                {
                    const auto it = entities.find(query.entity.id);
                    return it != entities.end() && it->second.destroyed;
                });
            d.registerQueryHandler<dst::GetDestructionStateQuery>(
                [this](const dst::GetDestructionStateQuery& query)
                {
                    services::DestructionStateData answer = state;
                    if (!query.includeDestructibles)
                    {
                        answer.destructibles.clear();
                    }
                    if (!query.includeFragments)
                    {
                        answer.fragments.clear();
                    }
                    return answer;
                });
            d.registerCommandHandler<dst::ApplyDamageCommand>(
                [this](const dst::ApplyDamageCommand& command)
                {
                    damages.push_back(command);
                    const services::DestructibleComponentData& data = destructibleOf(command.entity.id);
                    if (data.damageFilter != DamageType::Any && command.damageType != DamageType::Any &&
                        data.damageFilter != command.damageType)
                    {
                        return;
                    }
                    float& health = entities.at(command.entity.id).health;
                    health = std::max(0.0f, health - command.amount);
                    if (health <= data.destructionThreshold)
                    {
                        breakEntity(command.entity.id);
                    }
                });
            d.registerCommandHandler<dst::TriggerDestructionCommand>(
                [this](const dst::TriggerDestructionCommand& command)
                {
                    triggers.push_back(command);
                    breakEntity(command.entity.id);
                });
            d.registerCommandHandler<dst::ExplosionDamageCommand>(
                [this](const dst::ExplosionDamageCommand& command)
                {
                    explosions.push_back(command);
                    if (state.queuedExplosions >= state.budgets.maxQueuedExplosions)
                    {
                        return false;
                    }
                    ++state.queuedExplosions;
                    return true;
                });

            d.registerCommandHandler<events::undoredo::PushUndoableCommand>(
                [this](const events::undoredo::PushUndoableCommand& command) { undoStack.push_back(command.command); });
            d.subscribe<events::resource::ImportStartedNotification>(
                [this](const events::resource::ImportStartedNotification& n)
                { importsStarted.insert(importsStarted.end(), n.files.begin(), n.files.end()); });
            d.subscribe<events::resource::ImportCompletedNotification>(
                [this](const events::resource::ImportCompletedNotification& n)
                { importsCompleted.insert(importsCompleted.end(), n.results.begin(), n.results.end()); });
        }
    };

    struct DestructionFixture
    {
        DispatcherScope dispatcherScope;
        FakeDestructionEngine engine;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        explicit DestructionFixture(const char* directory)
        {
            engine.assets = makeTestDirectory(directory);
            engine.registerHandlers();
            engine.entities[kRootId].name = "Root";
            const mcp::tools::ToolContext context{queue};
            mcp::tools::registerComponentTools(registry, context);
            mcp::tools::registerDestructionTools(registry, context);
        }

        ~DestructionFixture()
        {
            std::error_code ec;
            fs::remove_all(engine.assets, ec);
        }

        DestructionFixture(const DestructionFixture&) = delete;
        DestructionFixture& operator=(const DestructionFixture&) = delete;

        const mcp::ToolDef& tool(const char* name) const
        {
            const auto found = registry.find(name);
            REQUIRE(found.get() != nullptr);
            return *found; // the registry keeps it alive
        }

        // A Worker tool blocks on runOnMain; this thread plays the editor main thread.
        mcp::ToolResult call(const char* name, const json& args)
        {
            const mcp::ToolDef& def = tool(name);
            if (def.affinity == mcp::ThreadAffinity::Main)
            {
                return def.handler(args);
            }
            auto future = std::async(std::launch::async, [&def, args]() { return def.handler(args); });
            while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
            {
                queue.drain(std::chrono::milliseconds(8));
            }
            return future.get();
        }

        json callOk(const char* name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            INFO(name << " failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        // The message of an ArgError the call throws.
        std::string argError(const char* name, const json& args)
        {
            try
            {
                call(name, args);
            }
            catch (const mcp::ArgError& e)
            {
                return e.what();
            }
            catch (const std::exception& e)
            {
                return std::string("<not an ArgError: ") + e.what() + ">";
            }
            return "<no error>";
        }

        // The failure of a call, whether reported in-band (isError) or thrown.
        std::string failure(const char* name, const json& args)
        {
            try
            {
                const mcp::ToolResult result = call(name, args);
                return result.isError ? result.text : std::string("<no error>");
            }
            catch (const std::exception& e)
            {
                return e.what();
            }
        }

        json setDestructible(const json& data)
        {
            return callOk("component_set", {{"entity", kCrate}, {"type", "Destructible"}, {"data", data}})["data"];
        }

        std::string setError(const json& data)
        {
            return argError("component_set", {{"entity", kCrate}, {"type", "Destructible"}, {"data", data}});
        }
    };

    services::FragmentStateInfo piece(uint64_t entity, FragmentState state, uint32_t frame, uint64_t source,
                                      uint32_t index)
    {
        services::FragmentStateInfo info;
        info.entity = handleOf(entity);
        info.name = "Fragment_" + std::to_string(index);
        info.state = state;
        info.spawnFrame = frame;
        info.sourceEntityId = source;
        info.fragmentIndex = index;
        info.submeshIndex = static_cast<int32_t>(index);
        return info;
    }

    std::vector<uint64_t> entitiesOf(const json& list)
    {
        std::vector<uint64_t> ids;
        for (const json& entry : list)
        {
            ids.push_back(entry.at("entity").get<uint64_t>());
        }
        return ids;
    }
}

TEST_SUITE("McpDestructionTools")
{
    TEST_CASE("VK-1844: registering the destruction tools dispatches nothing")
    {
        DispatcherScope scope; // no handlers at all: any dispatch would throw
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;
        const mcp::tools::ToolContext context{queue};
        CHECK_NOTHROW(mcp::tools::registerDestructionTools(registry, context));
        CHECK(registry.size() == 5);
    }

    TEST_CASE("VK-1844: the destruction tools have closed schemas and their annotations")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Registration");
        struct Expected
        {
            const char* name;
            mcp::ThreadAffinity affinity;
            bool readOnly;
            bool destructive;
            long long timeoutMs;
            json required;
        };
        const std::vector<Expected> expected{
            {"destruction_fracture_mesh", mcp::ThreadAffinity::Worker, false, false, 300000, json::array({"mesh"})},
            {"destruction_damage", mcp::ThreadAffinity::Main, false, true, 10000, json::array({"entity", "amount"})},
            {"destruction_trigger", mcp::ThreadAffinity::Main, false, true, 10000, json::array({"entity"})},
            {"destruction_explode", mcp::ThreadAffinity::Main, false, true, 10000, json::array({"center"})},
            {"destruction_get_state", mcp::ThreadAffinity::Main, true, false, 10000, json::array()}};
        for (const Expected& entry : expected)
        {
            CAPTURE(entry.name);
            const mcp::ToolDef& def = fixture.tool(entry.name);
            CHECK(def.affinity == entry.affinity);
            CHECK(def.readOnly == entry.readOnly);
            CHECK(def.destructive == entry.destructive);
            CHECK(def.timeout.count() == entry.timeoutMs);
            CHECK(def.inputSchema["additionalProperties"] == false);
            CHECK(def.inputSchema.value("required", json::array()) == entry.required);
        }

        // The importer's own ranges and names.
        const json& fracture = fixture.tool("destruction_fracture_mesh").inputSchema["properties"];
        CHECK(fracture.size() == 8);
        CHECK(fracture["fragmentCount"]["minimum"] == 2);
        CHECK(fracture["fragmentCount"]["maximum"] == 100);
        CHECK(fracture["distribution"]["enum"] == json::array({"Uniform", "Clustered"}));
        CHECK(fracture["seed"]["minimum"] == 0);
        CHECK(fracture["seed"]["maximum"] == 4294967295u);
    }

    TEST_CASE("VK-1844: the action tools need a running game")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Guards");
        fixture.engine.addCrate();
        const std::vector<std::pair<const char*, json>> calls{
            {"destruction_damage", {{"entity", kCrate}, {"amount", 10}}},
            {"destruction_trigger", {{"entity", kCrate}}},
            {"destruction_explode", {{"center", {0, 0, 0}}}}};

        SUBCASE("Edit mode")
        {
            fixture.engine.playMode = false;
            for (const auto& [name, args] : calls)
            {
                CAPTURE(name);
                CHECK(contains(fixture.failure(name, args), std::string(name) + " works in Play mode only: call play_start"));
            }
            CHECK(contains(fixture.failure("destruction_trigger", {{"entity", kCrate}}), "delete the authored entity"));
        }
        SUBCASE("a scene load is pending")
        {
            fixture.engine.loadPending = true;
            for (const auto& [name, args] : calls)
            {
                CAPTURE(name);
                CHECK(contains(fixture.failure(name, args), "while a scene load is in progress"));
            }
        }
        CHECK(fixture.engine.actions() == 0);
        CHECK(fixture.engine.entities.contains(kCrate));
    }

    TEST_CASE("VK-1844: the action tools refuse a wrong target or argument before they act")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Arguments");
        fixture.engine.addCrate();
        fixture.engine.entities[11].name = "Lamp";
        fixture.engine.addCrate(12);
        fixture.engine.entities[12].destroyed = true;

        CHECK(contains(fixture.failure("destruction_trigger", {{"entity", 99}}), "Entity 99 (argument 'entity') does not exist"));
        CHECK(contains(fixture.failure("destruction_trigger", {{"entity", 11}}),
                       "Entity 11 ('Lamp') has no Destructible component"));
        CHECK(contains(fixture.failure("destruction_damage", {{"entity", 12}, {"amount", 1}}),
                       "Entity 12 ('Crate') is already broken"));

        CHECK(contains(fixture.argError("destruction_trigger", {{"entity", kCrate}, {"force", -1}}), "force"));
        CHECK(contains(fixture.argError("destruction_trigger", {{"entity", kCrate}, {"speed", 1}}), "speed"));
        CHECK(contains(fixture.argError("destruction_trigger", {{"entity", kCrate}, {"point", {1, 2}}}), "point"));
        CHECK(contains(fixture.argError("destruction_damage", {{"entity", kCrate}}), "amount"));
        CHECK(fixture.argError("destruction_damage", {{"entity", kCrate}, {"amount", 0}}) == "'amount' must be above 0");
        CHECK(contains(fixture.argError("destruction_damage", {{"entity", kCrate}, {"amount", 1}, {"damageType", "Fire"}}),
                       "damageType"));
        CHECK(contains(fixture.argError("destruction_explode", json::object()), "center"));
        CHECK(fixture.argError("destruction_explode", {{"center", {0, 0, 0}}, {"radius", 0}}) == "'radius' must be above 0");
        CHECK(contains(fixture.argError("destruction_explode", {{"center", {0, 0, 0}}, {"upwardBias", 11}}), "upwardBias"));
        CHECK(fixture.engine.actions() == 0);
    }

    TEST_CASE("VK-1844: destruction_damage reports the health, the filter and the break")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Damage");
        services::DestructibleComponentData& crate = fixture.engine.addCrate();
        crate.damageFilter = DamageType::Explosive;

        // Ignored by the filter.
        json out = fixture.callOk("destruction_damage", {{"entity", kCrate}, {"amount", 30}, {"damageType", "Melee"}});
        CHECK(out["applied"] == false);
        CHECK(out["healthBefore"] == 100.0);
        CHECK(out["healthAfter"] == 100.0);
        CHECK(out["destroyed"] == false);
        CHECK(out["launchSpeed"].is_null());
        CHECK(contains(out["note"].get<std::string>(), "Its damageFilter is Explosive, so Melee damage is ignored"));
        out = fixture.callOk("destruction_damage", {{"entity", kCrate}, {"amount", 30}, {"damageType", "Collision"}});
        CHECK(out["applied"] == false); // VK-1954
        CHECK(out["damageType"] == "Collision");
        CHECK((fixture.engine.damages.at(1).damageType == DamageType::Collision));
        fixture.engine.damages.pop_back();

        // A hit. Without a point it lands on the entity.
        out = fixture.callOk("destruction_damage", {{"entity", kCrate}, {"amount", 30}, {"direction", {0, 0, -1}}});
        CHECK(out["entity"] == kCrate);
        CHECK(out["name"] == "Crate");
        CHECK(out["applied"] == true);
        CHECK(out["damageType"] == "Any");
        CHECK(out["healthAfter"] == 70.0);
        CHECK(out["maxHealth"] == 100.0);
        CHECK(out["fragmentsQueued"] == 0);
        CHECK_FALSE(out.contains("note"));
        REQUIRE(fixture.engine.damages.size() == 2);
        CHECK(fixture.engine.damages[1].amount == 30.0f);
        CHECK(fixture.engine.damages[1].damageType == DamageType::Any);
        CHECK((fixture.engine.damages[1].impactPoint == glm::vec3(1.0f, 2.0f, 3.0f)));
        CHECK((fixture.engine.damages[1].impactDirection == glm::vec3(0.0f, 0.0f, -1.0f)));

        // The last one breaks it: 200 kg m/s for each of ten pieces of 0.1 kg.
        out = fixture.callOk("destruction_damage",
                             {{"entity", kCrate}, {"amount", 200}, {"damageType", "Explosive"}, {"point", {4, 5, 6}}});
        CHECK((fixture.engine.damages[2].impactPoint == glm::vec3(4.0f, 5.0f, 6.0f)));
        CHECK(out["destroyed"] == true);
        CHECK(out["healthBefore"] == 70.0);
        CHECK(out["healthAfter"] == 0.0);
        CHECK(out["fragmentsQueued"] == 10);
        CHECK(out["fragmentsDropped"] == 0);
        CHECK(out["launchSpeed"].get<double>() == doctest::Approx(2000.0));
        CHECK(fixture.engine.undoStack.empty());
    }

    TEST_CASE("VK-1844: destruction_trigger reports the queued pieces and how fast they start")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Trigger");
        services::DestructibleComponentData& crate = fixture.engine.addCrate();

        SUBCASE("a chosen force")
        {
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}, {"force", 0.3}});
            CHECK(out["fractureAsset"] == "props/crate_fractured.vfMesh");
            CHECK(out["fragmentsQueued"] == 10);
            CHECK(out["spawnQueueLength"] == 10);
            CHECK(out["launchSpeed"].get<double>() == doctest::Approx(3.0)); // 0.3 kg m/s for 0.1 kg
            CHECK(out["paused"] == false);
            CHECK_FALSE(out.contains("note"));
            REQUIRE(fixture.engine.triggers.size() == 1);
            CHECK(fixture.engine.triggers[0].force == 0.3f);
            CHECK((fixture.engine.triggers[0].impactPoint == glm::vec3(1.0f, 2.0f, 3.0f)));
        }
        SUBCASE("the engine's default force")
        {
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}});
            CHECK(fixture.engine.triggers.at(0).force == dst::TriggerDestructionCommand{}.force);
            CHECK(out["launchSpeed"].get<double>() == doctest::Approx(100.0));
        }
        SUBCASE("a full spawn queue, while paused")
        {
            fixture.engine.state.spawnQueueLength = 195;
            fixture.engine.state.droppedSpawns = 7; // earlier breaks: not this one's
            fixture.engine.paused = true;
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}});
            CHECK(out["fragmentsQueued"] == 5);
            CHECK(out["fragmentsDropped"] == 5);
            CHECK(out["spawnQueueLength"] == 200);
            CHECK(out["paused"] == true);
            const std::string note = out["note"].get<std::string>();
            CHECK(contains(note, "5 piece(s) are lost: the spawn queue holds at most 200"));
            CHECK(contains(note, "play_step"));
        }
        SUBCASE("a limit below the pieces of the mesh")
        {
            crate.maxFragments = 4;
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}, {"force", 0.3}});
            CHECK(out["fragmentsQueued"] == 4);
            CHECK(out["launchSpeed"].get<double>() == doctest::Approx(1.2)); // 0.3 kg m/s for 0.25 kg
        }
        SUBCASE("a limit above them")
        {
            crate.maxFragments = 40;
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}, {"force", 0.3}});
            CHECK(out["fragmentsQueued"] == 10);
            CHECK(out["launchSpeed"].get<double>() == doctest::Approx(3.0)); // the ten share the whole kilogram
        }
        SUBCASE("no fracture mesh")
        {
            crate.fractureAssetRef = {};
            const json out = fixture.callOk("destruction_trigger", {{"entity", kCrate}});
            CHECK(out["fractureAsset"].is_null());
            CHECK(out["fragmentsQueued"] == 0);
            CHECK(out["launchSpeed"].is_null());
            CHECK(contains(out["note"].get<std::string>(), "broke without pieces"));
        }
        CHECK_FALSE(fixture.engine.entities.contains(kCrate));
        CHECK(fixture.engine.undoStack.empty());
    }

    TEST_CASE("VK-1844: destruction_explode passes every field and reports a full queue")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Explode");
        json out = fixture.callOk("destruction_explode", {{"center", {1, 2, 3}}, {"radius", 8}, {"damage", 50},
                                                          {"force", 12}, {"damageType", "Ballistic"}, {"upwardBias", 0}});
        CHECK(out["queued"] == true);
        CHECK(out["queuedExplosions"] == 1);
        CHECK(out["damageType"] == "Ballistic");
        CHECK_FALSE(out.contains("note"));
        REQUIRE(fixture.engine.explosions.size() == 1);
        CHECK((fixture.engine.explosions[0].center == glm::vec3(1.0f, 2.0f, 3.0f)));
        CHECK(fixture.engine.explosions[0].radius == 8.0f);
        CHECK(fixture.engine.explosions[0].damage == 50.0f);
        CHECK(fixture.engine.explosions[0].force == 12.0f);
        CHECK(fixture.engine.explosions[0].damageType == DamageType::Ballistic);
        CHECK(fixture.engine.explosions[0].upwardBias == 0.0f);

        // What is left out has the engine's value.
        fixture.engine.paused = true;
        out = fixture.callOk("destruction_explode", {{"center", {0, 0, 0}}});
        const dst::ExplosionDamageCommand defaults;
        REQUIRE(fixture.engine.explosions.size() == 2);
        CHECK(fixture.engine.explosions[1].radius == defaults.radius);
        CHECK(fixture.engine.explosions[1].damage == defaults.damage);
        CHECK(fixture.engine.explosions[1].force == defaults.force);
        CHECK(fixture.engine.explosions[1].damageType == defaults.damageType);
        CHECK(fixture.engine.explosions[1].upwardBias == defaults.upwardBias);
        CHECK(contains(out["note"].get<std::string>(), "Play is paused"));

        fixture.engine.state.queuedExplosions = 64;
        CHECK(contains(fixture.failure("destruction_explode", {{"center", {0, 0, 0}}}), "The explosion queue is full (64)"));
    }

    TEST_CASE("VK-1844: destruction_get_state lists the destructibles and the newest pieces first")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_State");
        const asset::AssetRef mesh = fixture.engine.addMesh("props/crate_fractured.vfMesh", 10);
        services::DestructionStateData& state = fixture.engine.state;
        for (const uint64_t id : {uint64_t{7}, uint64_t{3}})
        {
            services::DestructibleState destructible;
            destructible.entity = handleOf(id);
            destructible.name = "Crate " + std::to_string(id);
            destructible.currentHealth = 40.0f;
            destructible.maxHealth = 100.0f;
            destructible.fractureAssetRef = mesh;
            destructible.maxFragments = 4;
            state.destructibles.push_back(destructible);
        }
        state.fragments = {piece(101, FragmentState::Active, 3, 40, 1), piece(102, FragmentState::Sleeping, 3, 40, 0),
                           piece(103, FragmentState::Pooled, 9, 41, 0), piece(104, FragmentState::FadingOut, 2, 41, 2),
                           piece(105, FragmentState::Active, 3, 39, 5)};
        for (services::FragmentStateInfo& fragment : state.fragments)
        {
            fragment.meshRef = mesh;
        }
        state.fragments[0].sourceName = "Crate";
        state.fragments[0].elapsed = 0.5f;
        state.fragments[0].position = glm::vec3(1.0f, 2.0f, 3.0f);
        state.frame = 12;
        state.spawnQueueLength = 4;
        state.droppedSpawns = 6;
        state.queuedExplosions = 1;
        state.queuedPropagations = 2;
        state.queuedSources = {{40, "Crate", 4}};

        SUBCASE("everything")
        {
            state.cameraPosition = glm::vec3(4.0f, 5.0f, 6.0f);
            const json out = fixture.callOk("destruction_get_state", json::object());
            CHECK(out["playing"] == true);
            CHECK(out["paused"] == false);
            CHECK(out["frame"] == 12);
            CHECK(out["camera"] == json::array({4.0, 5.0, 6.0}));
            CHECK(out["budgets"] == json{{"maxActiveFragments", 500}, {"maxSpawnsPerFrame", 5}, {"maxQueuedSpawns", 200},
                                         {"maxPooledFragments", 100}, {"maxFragmentsPerEntity", 100},
                                         {"maxQueuedExplosions", 64}, {"fadeOutSeconds", 1.5}});
            CHECK(out["counts"] == json{{"active", 2}, {"sleeping", 1}, {"fadingOut", 1}, {"pooled", 1}});
            CHECK(out["spawnQueue"]["length"] == 4);
            CHECK(out["spawnQueue"]["dropped"] == 6);
            CHECK(out["spawnQueue"]["sources"] ==
                  json::array({json{{"source", 40}, {"sourceName", "Crate"}, {"queued", 4}}}));
            CHECK(out["queuedExplosions"] == 1);
            CHECK(out["queuedPropagations"] == 2);
            CHECK(out["pools"] ==
                  json::array({json{{"fractureAsset", "props/crate_fractured.vfMesh"}, {"pooled", 1}}}));

            CHECK(entitiesOf(out["destructibles"]) == std::vector<uint64_t>{3, 7});
            CHECK(out["destructibles"][0]["health"] == 40.0);
            CHECK(out["destructibles"][0]["fractureAsset"] == "props/crate_fractured.vfMesh");
            CHECK(out["destructibles"][0]["maxFragments"] == 4);
            CHECK(out["destructibleCount"] == 2);
            CHECK(out["destructiblesTruncated"] == false);

            // Frame 3 (source 39, then 40 in the order of its pieces), frame 2, then the pool.
            CHECK(entitiesOf(out["fragments"]) == std::vector<uint64_t>{105, 102, 101, 104, 103});
            CHECK(out["fragmentCount"] == 5);
            CHECK(out["fragmentsTruncated"] == false);
            CHECK(out["fragments"][0]["sourceName"].is_null()); // no longer known
            const json& crate = out["fragments"][2];
            CHECK(crate["source"] == 40);
            CHECK(crate["sourceName"] == "Crate");
            CHECK(crate["fragmentIndex"] == 1);
            CHECK(crate["submesh"] == 1);
            CHECK(crate["state"] == "Active");
            CHECK(crate["mesh"] == "props/crate_fractured.vfMesh");
            CHECK(crate["material"].is_null());
            CHECK(crate["spawnFrame"] == 3);
            CHECK(crate["age"] == 0.5);
            CHECK(crate["position"] == json::array({1.0, 2.0, 3.0}));
            CHECK(out["fragments"][4]["state"] == "Pooled");
        }
        SUBCASE("cut to max, the counts stay whole")
        {
            const json out = fixture.callOk("destruction_get_state", {{"max", 1}});
            CHECK(entitiesOf(out["fragments"]) == std::vector<uint64_t>{105});
            CHECK(out["fragmentCount"] == 5);
            CHECK(out["fragmentsTruncated"] == true);
            CHECK(entitiesOf(out["destructibles"]) == std::vector<uint64_t>{3});
            CHECK(out["destructibleCount"] == 2);
            CHECK(out["destructiblesTruncated"] == true);
            CHECK(out["counts"]["active"] == 2);
            CHECK(out["camera"].is_null());
        }
        SUBCASE("one broken entity, without the pool")
        {
            json out = fixture.callOk("destruction_get_state", {{"source", 41}});
            CHECK(entitiesOf(out["fragments"]) == std::vector<uint64_t>{104, 103});
            CHECK(out["counts"]["active"] == 2);
            out = fixture.callOk("destruction_get_state", {{"source", 41}, {"includePooled", false}});
            CHECK(entitiesOf(out["fragments"]) == std::vector<uint64_t>{104});
            CHECK(out["fragmentCount"] == 1);
            CHECK(out["counts"]["pooled"] == 1);
        }
        SUBCASE("Edit mode, and bad arguments")
        {
            fixture.engine.playMode = false;
            CHECK(fixture.callOk("destruction_get_state", json::object())["playing"] == false);
            CHECK(contains(fixture.argError("destruction_get_state", {{"max", 0}}), "max"));
            CHECK(contains(fixture.argError("destruction_get_state", {{"entity", 40}}), "entity"));
        }
    }

    TEST_CASE("VK-1844: component_add Destructible with a fracture mesh")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Add");
        fixture.engine.playMode = false;
        fixture.engine.entities[kCrate].name = "Crate";
        fixture.engine.addMesh("props/crate_fractured.vfMesh", 7);
        const json args{{"entity", kCrate}, {"type", "Destructible"},
                        {"data", {{"fractureAssetRef", "props/crate_fractured.vfMesh"}, {"maxHealth", 50}}}};

        SUBCASE("added, undone, redone")
        {
            const json data = fixture.callOk("component_add", args)["data"];
            CHECK(data["fractureAssetRef"] == "props/crate_fractured.vfMesh");
            CHECK(data["maxFragments"] == 0); // every piece of the mesh, whatever a Reimport makes of it (VK-1958)
            CHECK(data["maxHealth"] == 50.0);
            CHECK(data["currentHealth"] == 50.0);
            CHECK(data["isDestroyed"] == false);
            CHECK(data["damageFilter"] == "Any");
            CHECK(data["warnings"].empty());

            REQUIRE(fixture.engine.undoStack.size() == 1);
            fixture.engine.undoStack[0]->undo();
            CHECK_FALSE(fixture.engine.entities.at(kCrate).destructible.has_value());
            fixture.engine.undoStack[0]->execute();
            CHECK(fixture.engine.destructibleOf(kCrate).fractureAssetRef.isValid());
            CHECK(fixture.engine.destructibleOf(kCrate).maxHealth == 50.0f);
        }
        SUBCASE("without a mesh to draw")
        {
            fixture.engine.entities[kCrate].hasMesh = false;
            CHECK(contains(fixture.failure("component_add", args), "a Destructible needs a Mesh"));
            CHECK_FALSE(fixture.engine.entities.at(kCrate).destructible.has_value());
            CHECK(fixture.engine.undoStack.empty());
        }
        SUBCASE("in Play")
        {
            fixture.engine.playMode = true;
            CHECK(contains(fixture.failure("component_add", args), "in Play mode; call play_stop first"));
            CHECK_FALSE(fixture.engine.entities.at(kCrate).destructible.has_value());
        }
    }

    TEST_CASE("VK-1958: component_set keeps maxFragments apart from the mesh and refuses an unbroken one")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Set");
        fixture.engine.playMode = false;
        fixture.engine.addCrate().maxFragments = 3;
        fixture.engine.addMesh("props/barrel_fractured.vfMesh", 5);
        fixture.engine.addMesh("props/barrel.vfMesh", 0);
        const services::DestructibleComponentData& stored = fixture.engine.destructibleOf(kCrate);

        SUBCASE("a new fracture mesh leaves the limit alone, and a limit below its pieces warns")
        {
            const json data = fixture.setDestructible({{"fractureAssetRef", "props/barrel_fractured.vfMesh"}});
            CHECK(data["maxFragments"] == 3);
            REQUIRE(data["warnings"].size() == 1);
            CHECK(data["warnings"][0] == "maxFragments is 3, so only 3 of the fracture mesh's 5 pieces will appear");
        }
        SUBCASE("no limit")
        {
            const json data = fixture.setDestructible({{"maxFragments", 0}});
            CHECK(data["maxFragments"] == 0);
            CHECK(data["warnings"].empty());
        }
        SUBCASE("no fracture mesh any more")
        {
            const json data = fixture.setDestructible({{"fractureAssetRef", ""}});
            CHECK(data["fractureAssetRef"] == "");
            CHECK(data["maxFragments"] == 3);
            REQUIRE(data["warnings"].size() == 1);
            CHECK(contains(data["warnings"][0].get<std::string>(), "it breaks without pieces"));
        }
        SUBCASE("a limit above the pieces of the mesh")
        {
            const json data = fixture.setDestructible({{"maxFragments", 12}});
            CHECK(data["maxFragments"] == 12);
            CHECK(data["warnings"].empty());
        }
        SUBCASE("refusals change nothing")
        {
            const std::string intact = fixture.setError({{"fractureAssetRef", "props/barrel.vfMesh"}});
            CHECK(contains(intact, "'props/barrel.vfMesh' has no fracture data"));
            CHECK(contains(intact, "destruction_fracture_mesh"));
            CHECK(contains(fixture.setError({{"fractureAssetRef", "props/none.vfMesh"}}), "fractureAssetRef"));
            CHECK(contains(fixture.setError({{"onDestroyVFX", "props/barrel.vfMesh"}}), "onDestroyVFX"));
            CHECK(contains(fixture.setError({{"destructionThreshold", 150}}), "must not be above maxHealth"));
            CHECK(contains(fixture.setError({{"currentHealth", 10}}), "read-only"));
            CHECK(contains(fixture.setError({{"maxFragments", 101}}), "maxFragments"));
            CHECK(contains(fixture.setError({{"fragmentCount", 5}}), "unknown data key 'fragmentCount'"));
            CHECK(contains(fixture.setError({{"mode", "OneShot"}}), "unknown data key 'mode'")); // VK-1954
            CHECK(contains(fixture.setError({{"glue", 1}}), "glue"));
            fixture.engine.playMode = true;
            CHECK(contains(fixture.failure("component_set", {{"entity", kCrate}, {"type", "Destructible"},
                                                             {"data", {{"maxHealth", 10}}}}), "in Play mode"));
            CHECK(fixture.engine.writes == 0);
            CHECK(fixture.engine.undoStack.empty());
            CHECK(stored.maxFragments == 3);
            CHECK(stored.maxHealth == 100.0f);
        }
        SUBCASE("what component_get reports passes back without a write")
        {
            json data = fixture.callOk("component_get", {{"entity", kCrate}, {"type", "Destructible"}})["data"];
            for (const char* key : {"currentHealth", "isDestroyed", "warnings"})
            {
                CHECK(data.erase(key) == 1);
            }
            CHECK(data.size() == mcp::tools::destructiontool::destructibleTable().fields.size());
            fixture.setDestructible(data);
            CHECK(fixture.engine.writes == 0);
        }
    }

    TEST_CASE("VK-1844: an undo restores the Destructible, but not into a running game")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Undo");
        fixture.engine.playMode = false;
        services::DestructibleComponentData& crate = fixture.engine.addCrate();
        crate.maxHealth = 50000.0f; // a scene file may hold what the tools refuse as input
        crate.maxFragments = 5000;
        fixture.setDestructible({{"maxHealth", 20}, {"fragmentLifetime", 3}, {"maxFragments", 6}});
        REQUIRE(fixture.engine.undoStack.size() == 1);
        CHECK(crate.maxHealth == 20.0f);

        fixture.engine.playMode = true;
        CHECK_NOTHROW(fixture.engine.undoStack[0]->undo()); // logs the skipped step
        CHECK(crate.maxHealth == 20.0f);

        fixture.engine.playMode = false;
        fixture.engine.undoStack[0]->undo();
        CHECK(crate.maxHealth == 50000.0f);
        CHECK(crate.fragmentLifetime == 10.0f);
        CHECK(crate.maxFragments == 5000);
        fixture.engine.undoStack[0]->execute();
        CHECK(crate.maxHealth == 20.0f);
        CHECK(crate.fragmentLifetime == 3.0f);
    }

    TEST_CASE("VK-1844: destruction_fracture_mesh breaks a mesh of the project")
    {
        DestructionFixture fixture("VertexForge_McpDestruction_Fracture");
        const fs::path props = fixture.engine.assets / "props";
        fs::create_directories(props);
        std::ofstream(props / "cube.obj", std::ios::binary) << import_fixture::cubeObj;
        import::builtin::ensureRegistered();
        const auto imported = controllers::Import::importFilesInto(
            {importConfig::ImportFiles((props / "cube.obj").string(), importConfig::ImportConfig{})}, props.string());
        REQUIRE(imported.failureCount == 0);
        const json args{{"mesh", "props/cube.vfMesh"}, {"fragmentCount", 8}, {"seed", 4000000000u}, {"convexHulls", false}};

        json out = fixture.callOk("destruction_fracture_mesh", args);
        CHECK(out["mesh"] == "props/cube.vfMesh");
        CHECK(out["fractureAsset"] == "props/cube_fractured.vfMesh");
        CHECK(fs::exists(props / "cube_fractured.vfMesh"));
        CHECK(out["requestedCount"] == 8);
        const uint32_t pieces = out["fragmentCount"].get<uint32_t>();
        CHECK(pieces >= 2);
        CHECK(pieces <= 8);
        CHECK(out["replaced"] == false);
        CHECK(out["sourceSubmeshes"] == 1);
        CHECK(out["settings"]["seed"] == 4000000000u);
        CHECK(out["settings"]["distribution"] == "Uniform");
        CHECK(out["settings"]["convexHulls"] == false);
        CHECK(out["recordedForReimport"] == true);
        CHECK(out["warnings"] == json::array());

        // Announced like an import, so that the asset database and the previews see it.
        REQUIRE(fixture.engine.importsStarted.size() == 1);
        REQUIRE(fixture.engine.importsCompleted.size() == 1);
        CHECK(fixture.engine.importsCompleted[0].success);
        CHECK(fs::path(fixture.engine.importsCompleted[0].outputPath).filename() == "cube_fractured.vfMesh");

        out = fixture.callOk("destruction_fracture_mesh", args);
        CHECK(out["replaced"] == true);
        CHECK(out["fragmentCount"] == pieces);

        // An option without effect is mentioned, a wrong one refused before anything runs.
        const std::size_t announced = fixture.engine.importsStarted.size();
        CHECK(contains(fixture.argError("destruction_fracture_mesh", {{"mesh", "props/none.vfMesh"}}), "does not exist"));
        CHECK(contains(fixture.argError("destruction_fracture_mesh", {{"mesh", "props/cube.obj"}}), "argument 'mesh'"));
        CHECK(contains(fixture.argError("destruction_fracture_mesh", {{"mesh", "../cube.vfMesh"}}), "argument 'mesh'"));
        CHECK(contains(fixture.argError("destruction_fracture_mesh", {{"mesh", "props/cube.vfMesh"}, {"fragmentCount", 1}}),
                       "fragmentCount"));
        CHECK(contains(fixture.argError("destruction_fracture_mesh", {{"mesh", "props/cube.vfMesh"}, {"distribution", "Grid"}}),
                       "distribution"));
        CHECK(fixture.engine.importsStarted.size() == announced);

        const std::string itself = fixture.failure("destruction_fracture_mesh", {{"mesh", "props/cube_fractured.vfMesh"}});
        CHECK(contains(itself, "Fracture failed: 'cube_fractured.vfMesh' is a fractured mesh itself"));
        CHECK(contains(itself, "Pieces made earlier are unchanged"));
    }
}
