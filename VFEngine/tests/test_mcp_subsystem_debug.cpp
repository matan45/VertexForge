#include <doctest.h>
#include <ostream> // doctest stringifies std::string_view and nlohmann::json through operator<<

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/SubsystemDebugSupport.hpp"

#include "data/DTOs.hpp"
#include "events/EventDispatcher.hpp"
#include "events/animation/AnimationBudgetEvents.hpp"
#include "events/audio/AudioSettingsEvents.hpp"
#include "events/audio/VoiceCaptureEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/navmesh/NavigationDebugEvents.hpp"
#include "events/render/RenderTextureEvents.hpp"
#include "events/scene/ComponentMediaEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/vfx/VFXRuntimeEvents.hpp"
#include "events/vfx/VFXSequenceRuntimeEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// VK-1818: the subsystem debug tools (vfx_debug_*, animation_debug_get, audio_debug_*, rtt_debug_get,
// streaming_debug_get, navigation_debug_get): the pure reply builders on hand-filled data, then the registered tools
// against fake dispatcher handlers.
namespace
{
    namespace dbg = mcp::tools::subsystemdebug;
    namespace rt = services::events::vfxruntime;
    using json = nlohmann::json;

    const std::optional<std::filesystem::path> noRoot;

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    std::string noteOf(const json& reply)
    {
        return reply.contains("note") ? reply.at("note").get<std::string>() : std::string();
    }

    // One member of every item of a list, in order.
    json column(const json& list, const char* key)
    {
        json out = json::array();
        for (const json& item : list.at("items"))
        {
            out.push_back(item.at(key));
        }
        return out;
    }

    services::EntityHandle handleOf(uint64_t id)
    {
        services::EntityHandle handle;
        handle.id = id;
        return handle;
    }

    services::VFXInstanceRow effect(uint32_t id, uint32_t particles, uint32_t entity = 0)
    {
        services::VFXInstanceRow row;
        row.id = id;
        row.particleCount = particles;
        row.entityId = entity;
        return row;
    }

    types::AudioVoiceRow voice(uint64_t handle, float level, types::AudioVoiceKind kind = types::AudioVoiceKind::Sound3D,
                               std::string bus = "SFX")
    {
        types::AudioVoiceRow row;
        row.handle = handle;
        row.level = level;
        row.kind = kind;
        row.busName = std::move(bus);
        row.position = {1.0f, 2.0f, 3.0f};
        row.distance = 7.5f;
        return row;
    }

    services::RenderTextureDebugInfo texture(uint32_t id, uint32_t priority, uint8_t updateMode = 0, bool enabled = true)
    {
        services::RenderTextureDebugInfo info;
        info.textureId = id;
        info.priority = priority;
        info.updateMode = updateMode;
        info.enabled = info.drawn = enabled;
        return info;
    }

    events::world::StreamingOverlayCell cell(int x, int z, world::SectorState state, bool exists = true)
    {
        events::world::StreamingOverlayCell out;
        out.coord = world::SectorCoord(x, z);
        out.state = state;
        out.exists = exists;
        return out;
    }

    // The 3 x 3 ring around (3, -1): the centre loaded, its +x neighbour loading, (2, -2) without a sector.
    dbg::StreamingState ringState()
    {
        dbg::StreamingState state;
        state.playMode = true;
        state.ring.summary.valid = true;
        state.ring.summary.center = world::SectorCoord(3, -1);
        state.ring.summary.radius = 1;
        for (int z = 0; z >= -2; --z)
        {
            for (int x = 2; x <= 4; ++x)
            {
                world::SectorState sector = world::SectorState::Unloaded;
                if (z == -1 && x == 3)
                {
                    sector = world::SectorState::Loaded;
                }
                else if (z == -1 && x == 4)
                {
                    sector = world::SectorState::Loading;
                }
                state.ring.cells.push_back(cell(x, z, sector, !(x == 2 && z == -2)));
            }
        }
        return state;
    }

    events::navmesh::CrowdAgentRow agent(uint64_t entity, std::optional<glm::vec3> target = std::nullopt,
                                         float stuckSeconds = 0.0f, uint64_t group = 0)
    {
        events::navmesh::CrowdAgentRow row;
        row.entity = handleOf(entity);
        row.velocity = {3.0f, 0.0f, 4.0f};
        row.target = target;
        row.stuckSeconds = stuckSeconds;
        row.groupId = group;
        return row;
    }

    json nameById(const services::EntityHandle& entity)
    {
        return "E" + std::to_string(entity.id);
    }

    // The agents and two group moves of the navigation cases.
    events::navmesh::NavigationDebugData movement()
    {
        events::navmesh::NavigationDebugData data;
        const glm::vec3 target{0.0f, 0.0f, 10.0f};
        data.agents = {agent(1), agent(2, target), agent(3, target, 0.2f, 3), agent(4, target, 0.0f, 3)};
        events::navmesh::GroupMoveRow older;
        older.id = 3;
        older.formation = navigation::FormationKind::Wedge;
        older.members = {{handleOf(3), false}, {handleOf(4), true}};
        older.corridor = {{0.0f, 0.0f, 0.0f}, {3.0f, 0.0f, 4.0f}, {3.0f, 0.0f, 10.0f}};
        events::navmesh::GroupMoveRow newer;
        newer.id = 5;
        data.groups = {older, newer};
        return data;
    }

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    // The registered tools over fake engine handlers.
    struct DebugToolFixture
    {
        DispatcherScope dispatcherScope;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        bool playMode = true;

        rt::VFXBudgetStatsResult vfxStats;
        bool vfxRunning = true; // false: the renderer ignores the limit
        std::vector<uint32_t> limitsSent;

        events::audio::VoiceCaptureState capture{true, false, false};

        std::vector<services::RenderTextureDebugInfo> textures;

        bool worldMode = false;
        int worldQueries = 0; // beyond IsWorldModeQuery
        std::vector<uint8_t> gridsAsked;
        events::world::StreamingRing ring;

        events::navmesh::NavigationDebugData navigation;

        DebugToolFixture()
        {
            vfxStats.maxEmitters = 256;
            auto& d = events::EventDispatcher::instance();
            d.registerQueryHandler<events::editor::IsPlayModeQuery>(
                [this](const events::editor::IsPlayModeQuery&) { return playMode; });

            d.registerQueryHandler<rt::GetVFXBudgetStatsQuery>(
                [this](const rt::GetVFXBudgetStatsQuery&) { return vfxStats; });
            d.registerQueryHandler<rt::GetVFXCullStateQuery>(
                [](const rt::GetVFXCullStateQuery&) { return rt::VFXCullStateResult{}; });
            d.registerQueryHandler<rt::GetVFXQualityTierQuery>(
                [](const rt::GetVFXQualityTierQuery&) { return vfx::VFXQualityTier::High; });
            d.registerQueryHandler<rt::GetVFXInstancesQuery>([](const rt::GetVFXInstancesQuery&)
            {
                return std::vector<services::VFXInstanceRow>{effect(1, 10), effect(2, 20)};
            });
            d.registerQueryHandler<rt::GetVFXRecentWarningsQuery>(
                [](const rt::GetVFXRecentWarningsQuery&) { return rt::VFXRecentWarningsResult{}; });
            d.registerQueryHandler<services::events::vfxsequence::GetVFXComboStatsQuery>(
                [](const services::events::vfxsequence::GetVFXComboStatsQuery&)
                {
                    return services::events::vfxsequence::VFXComboStatsResult{};
                });
            d.registerCommandHandler<rt::SetVFXSignificanceBudgetCommand>(
                [this](const rt::SetVFXSignificanceBudgetCommand& command)
                {
                    limitsSent.push_back(command.budget);
                    if (vfxRunning)
                    {
                        vfxStats.maxLiveInstances = command.budget;
                    }
                });

            d.registerQueryHandler<services::events::animation::GetAnimationBudgetStatsQuery>(
                [](const services::events::animation::GetAnimationBudgetStatsQuery&)
                {
                    return services::events::animation::AnimationBudgetStatsResult{};
                });
            d.registerQueryHandler<services::events::animation::GetAnimationLODConfigQuery>(
                [](const services::events::animation::GetAnimationLODConfigQuery&)
                {
                    return services::events::animation::AnimationLODConfigResult{};
                });

            d.registerQueryHandler<events::audio::GetVoiceCaptureStateQuery>(
                [this](const events::audio::GetVoiceCaptureStateQuery&) { return capture; });
            d.registerQueryHandler<events::audio::GetVoiceCountQuery>(
                [](const events::audio::GetVoiceCountQuery&) { return types::AudioVoiceStats{}; });
            d.registerQueryHandler<events::audio::GetActiveVoicesQuery>(
                [](const events::audio::GetActiveVoicesQuery&) { return std::vector<types::AudioVoiceRow>{}; });
            d.registerCommandHandler<events::audio::SetAgentVoiceCaptureCommand>(
                [this](const events::audio::SetAgentVoiceCaptureCommand& command)
                {
                    if (!capture.available)
                    {
                        return false;
                    }
                    capture.agent = command.enabled;
                    return true;
                });

            d.registerQueryHandler<services::events::rendertexture::GetActiveRenderTexturesQuery>(
                [this](const services::events::rendertexture::GetActiveRenderTexturesQuery&) { return textures; });
            // Entity 42 owns texture 4; entity 43's component has no live texture.
            d.registerQueryHandler<events::scene::GetSceneHierarchyQuery>([](const events::scene::GetSceneHierarchyQuery&)
            {
                services::SceneHierarchyData hierarchy;
                for (const uint64_t id : {41u, 42u, 43u})
                {
                    services::EntityData entity;
                    entity.handle = handleOf(id);
                    entity.name = "Entity" + std::to_string(id);
                    if (id != 41u)
                    {
                        entity.components.push_back(services::ComponentTypeId::RenderTexture);
                    }
                    hierarchy.entities.push_back(entity);
                }
                return hierarchy;
            });
            d.registerQueryHandler<events::scene::GetRenderTextureDataQuery>(
                [](const events::scene::GetRenderTextureDataQuery& query) -> std::optional<services::RenderTextureData>
                {
                    services::RenderTextureData data;
                    data.runtimeTextureId = query.entity.id == 42 ? 4 : 0;
                    return data;
                });

            d.registerQueryHandler<events::world::IsWorldModeQuery>(
                [this](const events::world::IsWorldModeQuery&) { return worldMode; });
            d.registerQueryHandler<events::world::GetStreamingRingQuery>(
                [this](const events::world::GetStreamingRingQuery& query)
                {
                    ++worldQueries;
                    gridsAsked.push_back(query.gridIndex);
                    return ring;
                });
            d.registerQueryHandler<events::world::GetWorldStreamingStatsQuery>(
                [this](const events::world::GetWorldStreamingStatsQuery& query)
                {
                    ++worldQueries;
                    gridsAsked.push_back(query.gridIndex);
                    return world::SectorStreamingConfig{};
                });
            d.registerQueryHandler<events::world::GetSectorPrefetchStatsQuery>(
                [this](const events::world::GetSectorPrefetchStatsQuery&)
                {
                    ++worldQueries;
                    return events::world::SectorPrefetchStats{};
                });

            d.registerQueryHandler<events::navmesh::GetNavigationDebugQuery>(
                [this](const events::navmesh::GetNavigationDebugQuery&) { return navigation; });
            // Entity 1 was deleted; every other one is "Entity<id>".
            d.registerQueryHandler<events::scene::GetEntityQuery>(
                [](const events::scene::GetEntityQuery& query) -> std::optional<services::EntityData>
                {
                    if (query.entity.id == 1)
                    {
                        return std::nullopt;
                    }
                    services::EntityData entity;
                    entity.handle = query.entity;
                    entity.name = "Entity" + std::to_string(query.entity.id);
                    return entity;
                });

            const mcp::tools::ToolContext context{queue};
            mcp::tools::registerSubsystemDebugTools(registry, context);
        }

        const mcp::ToolDef& tool(const char* name) const
        {
            const std::shared_ptr<const mcp::ToolDef> found = registry.find(name);
            REQUIRE(found.get() != nullptr);
            return *found;
        }

        json callOk(const char* name, const json& args = json::object())
        {
            const mcp::ToolResult result = tool(name).handler(args);
            INFO(name << " failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        // The failure of a call, whether reported in-band (isError) or thrown.
        std::string failure(const char* name, const json& args)
        {
            try
            {
                const mcp::ToolResult result = tool(name).handler(args);
                return result.isError ? result.text : std::string("<no error>");
            }
            catch (const std::exception& e)
            {
                return e.what();
            }
        }
    };
}

TEST_SUITE("McpSubsystemDebug")
{
    // ------------------------------------------------------------------
    // The reply builders
    // ------------------------------------------------------------------

    TEST_CASE("a list reports its total and what was left out")
    {
        const auto same = [](int value) { return json(value); };

        const json cut = dbg::listJson(std::vector<int>{1, 2, 3, 4, 5}, 3, same);
        CHECK(cut.at("total") == 5);
        CHECK(cut.at("returned") == 3);
        CHECK(cut.at("truncated") == true);
        CHECK(cut.at("items") == json::array({1, 2, 3}));

        const json whole = dbg::listJson(std::vector<int>{1, 2, 3, 4, 5}, 5, same);
        CHECK(whole.at("returned") == 5);
        CHECK(whole.at("truncated") == false);

        const json empty = dbg::listJson(std::vector<int>{}, 3, same);
        CHECK(empty.at("total") == 0);
        CHECK(empty.at("truncated") == false);
        CHECK(empty.at("items").is_array());
        CHECK(empty.at("items").empty());
    }

    TEST_CASE("VFX: instances by particles, warnings by recency, limits as null")
    {
        dbg::VfxState state;
        state.playMode = true;
        state.instances = {effect(7, 10), effect(3, 500, 57), effect(2, 500)};
        state.warnings = {{"a", "first", 1, 4}, {"b", "second", 3, 9}, {"c", "third", 1, 6}};
        state.budget.vfxCullDistance = 120.0f; // set, but culling is off below

        json out = dbg::vfxJson(state, 32, noRoot);
        CHECK(column(out.at("instances"), "id") == json::array({2, 3, 7}));
        CHECK(column(out.at("instances"), "entity") == json::array({nullptr, 57, nullptr}));
        CHECK(out.at("instances").at("items")[0].at("asset").is_null());
        CHECK(column(out.at("warnings"), "source") == json::array({"b", "c", "a"}));
        CHECK(out.at("warnings").at("items")[0].at("count") == 3);
        CHECK(out.at("budget").at("cullDistance").is_null());
        CHECK(out.at("qualityTier") == "High");
        CHECK(noteOf(out).empty());

        // The counts cover the whole list, whatever is returned.
        out = dbg::vfxJson(state, 1, noRoot);
        CHECK(out.at("instances").at("total") == 3);
        CHECK(column(out.at("instances"), "id") == json::array({2}));

        state.cull.valid = true;
        state.cull.distanceCullEnabled = true;
        state.cull.maxDrawDistance = 120.0f;
        CHECK(dbg::vfxJson(state, 32, noRoot).at("budget").at("cullDistance") == 120.0);
        state.cull.maxDrawDistance = 0.0f;
        CHECK(dbg::vfxJson(state, 32, noRoot).at("budget").at("cullDistance").is_null());

        dbg::VfxState idle;
        CHECK(contains(noteOf(dbg::vfxJson(idle, 32, noRoot)), "vfx_play"));
    }

    TEST_CASE("animation: the last Play frame split into on screen, off screen and idle")
    {
        services::events::animation::AnimationBudgetStatsResult stats;
        stats.totalAnimators = 10;
        stats.culledEntities = 3;
        stats.lodCounts[0] = 4;
        stats.lodCounts[1] = 1;
        const services::events::animation::AnimationLODConfigResult lod; // 25/75/150 m, every 1/2/6 frames

        const json out = dbg::animationJson(true, stats, lod);
        CHECK(out.at("animators") == 10);
        const json& frame = out.at("lastFrame");
        CHECK(frame.at("onScreen") == 5);
        CHECK(frame.at("offScreen") == 3);
        CHECK(frame.at("idle") == 2);
        REQUIRE(frame.at("lod").size() == 4);
        const double fromDistance[4] = {0.0, 25.0, 75.0, 150.0};
        const json everyFrames = json::array({1, 2, 6, nullptr});
        for (int level = 0; level < 4; ++level)
        {
            CAPTURE(level);
            CHECK(frame.at("lod")[level].at("level") == level);
            CHECK(frame.at("lod")[level].at("fromDistance") == fromDistance[level]);
            CHECK(frame.at("lod")[level].at("poseEveryFrames") == everyFrames[level]);
        }

        // Animators removed since that frame.
        services::events::animation::AnimationBudgetStatsResult fewer;
        fewer.totalAnimators = 2;
        fewer.culledEntities = 3;
        CHECK(dbg::animationJson(true, fewer, lod).at("lastFrame").at("idle") == 0);

        const json edit = dbg::animationJson(false, stats, lod);
        CHECK(edit.at("lastFrame").is_null());
        CHECK(contains(noteOf(edit), "Edit mode"));
    }

    TEST_CASE("audio: the note says why there are no voices")
    {
        dbg::AudioState state;
        state.counts.realVoices = 2;

        json out = dbg::audioJson(state, 32, noRoot); // no device
        CHECK(contains(noteOf(out), "No audio device"));
        CHECK(out.at("byBus").is_null());
        CHECK(out.at("streams").is_null());

        state.capture.available = true;
        out = dbg::audioJson(state, 32, noRoot);
        CHECK(contains(noteOf(out), "audio_debug_set {voiceDebug:true}"));
        CHECK(out.at("byBus").is_null());

        state.capture.agent = true;
        out = dbg::audioJson(state, 32, noRoot);
        CHECK(contains(noteOf(out), "just started"));
        CHECK(out.at("byBus") == json::array());
        CHECK(out.at("streams") == 0);

        state.counts.realVoices = 0;
        CHECK(contains(noteOf(dbg::audioJson(state, 32, noRoot)), "play_start"));
        state.playMode = true;
        CHECK(noteOf(dbg::audioJson(state, 32, noRoot)) == "Nothing is playing.");
    }

    TEST_CASE("audio: voices loudest first, with only the numbers that mean something")
    {
        dbg::AudioState state;
        state.playMode = true;
        state.capture = {true, true, false}; // the window's capture is enough
        state.voices = {voice(9, 0.1f), voice(8, 0.5f), voice(4, 0.5f)};

        json out = dbg::audioJson(state, 32, noRoot);
        CHECK(column(out.at("voices"), "handle") == json::array({"4", "8", "9"}));
        const json first = out.at("voices").at("items")[0];
        CHECK(first.at("level") == 0.5);
        CHECK(first.at("levelDb").get<double>() == doctest::Approx(-6.0206).epsilon(0.0001));
        CHECK(first.at("position") == json::array({1.0, 2.0, 3.0}));
        CHECK(first.at("distance") == 7.5);
        CHECK(first.at("kind") == "3D");
        CHECK(out.at("counts").at("maxReal").is_null()); // 0 = no limit
        CHECK(noteOf(out).empty());

        // A stream's handle uses bit 63, which a JSON number cannot carry exactly in every client.
        state.voices = {voice(0x8000000000000001ULL, 0.0f, types::AudioVoiceKind::Stream, "Music"), voice(1, 0.2f)};
        state.counts.maxRealVoices = 32;
        out = dbg::audioJson(state, 1, noRoot);
        CHECK(out.at("counts").at("maxReal") == 32);
        CHECK(out.at("streams") == 1);
        CHECK(out.at("byBus") == json::array({{{"bus", "Music"}, {"voices", 1}}, {{"bus", "SFX"}, {"voices", 1}}}));
        CHECK(column(out.at("voices"), "handle") == json::array({"1"}));

        out = dbg::audioJson(state, 32, noRoot);
        const json stream = out.at("voices").at("items")[1];
        CHECK(stream.at("handle") == "9223372036854775809");
        CHECK(stream.at("levelDb").is_null());
        CHECK(stream.at("position").is_null());
        CHECK(stream.at("distance").is_null());
    }

    TEST_CASE("render textures: render order, state and the EveryFrame advice")
    {
        dbg::RenderTextureState state;
        state.playMode = true;
        state.textures = {texture(1, 5), texture(9, 1), texture(4, 1), texture(6, 7, 2, false)};
        state.textures[0].submittedLastFrame = true;
        state.textures[1].hasRendered = true;
        state.owners[4] = {handleOf(42), "Minimap"};

        json out = dbg::renderTexturesJson(state, 32);
        const json& textures = out.at("textures");
        CHECK(column(textures, "id") == json::array({4, 9, 1, 6}));
        CHECK(column(textures, "state") == json::array({"pending", "idle", "rendered", "disabled"}));
        CHECK(column(textures, "entity") == json::array({42, nullptr, nullptr, nullptr}));
        CHECK(column(textures, "name") == json::array({"Minimap", nullptr, nullptr, nullptr}));
        CHECK(textures.at("items")[3].at("updateMode") == "FixedInterval");
        CHECK(out.at("everyFrame").at("active") == 3);
        CHECK(out.at("everyFrame").at("advisedMax") == 3);
        CHECK(noteOf(out).empty());

        state.textures.push_back(texture(10, 9));
        state.textures.push_back(texture(11, 9, 0, false));
        out = dbg::renderTexturesJson(state, 32);
        CHECK(out.at("everyFrame").at("active") == 4);
        CHECK(contains(noteOf(out), "4 EveryFrame"));

        state.textures.back().enabled = true; // its entity is switched off: nothing is rendered
        out = dbg::renderTexturesJson(state, 32);
        CHECK(out.at("everyFrame").at("active") == 4);
        CHECK(out.at("textures").at("items").back().at("enabled") == true);
        CHECK(out.at("textures").at("items").back().at("drawn") == false);

        CHECK(contains(noteOf(dbg::renderTexturesJson({}, 32)), "play_start"));
    }

    TEST_CASE("streaming: the existing sectors of the ring, nearest first")
    {
        dbg::StreamingState state = ringState();
        json out = dbg::streamingJson(state, 0, 64);

        CHECK(out.at("grid").at("center") == json::array({3, -1}));
        const json& states = out.at("ring").at("states");
        CHECK(states.at("loaded") == 1);
        CHECK(states.at("loading") == 1);
        CHECK(states.at("unloaded") == 6);
        CHECK(states.at("unloading") == 0);
        CHECK(states.at("prefetching") == 0);
        CHECK(states.at("prefetched") == 0);

        // By distance, then z, then x; (2, -2) has no sector.
        const json& sectors = out.at("sectors");
        CHECK(sectors.at("total") == 8);
        CHECK(column(sectors, "x") == json::array({3, 3, 2, 4, 3, 4, 2, 4}));
        CHECK(column(sectors, "z") == json::array({-1, -2, -1, -1, 0, -2, 0, 0}));
        CHECK(sectors.at("items")[0].at("state") == "loaded");
        CHECK(sectors.at("items")[0].at("distance") == 0.0);
        CHECK(sectors.at("items")[1].at("distance") == 1.0);
        CHECK(sectors.at("items")[3].at("state") == "loading");
        CHECK(sectors.at("items")[0].at("hlodTier").is_null());

        // A proxy may stand where the grid has no sector of its own.
        for (events::world::StreamingOverlayCell& one : state.ring.cells)
        {
            if (!one.exists)
            {
                one.hlodVisible = true;
                one.hlodTier = 1;
            }
        }
        out = dbg::streamingJson(state, 0, 64);
        CHECK(out.at("sectors").at("total") == 9);
        CHECK(out.at("ring").at("hlodCovered") == 1);
        CHECK(out.at("ring").at("states").at("unloaded") == 6);
        const json covered = out.at("sectors").at("items")[5]; // the first diagonal: z -2, x 2
        CHECK(covered.at("x") == 2);
        CHECK(covered.at("z") == -2);
        CHECK(covered.at("state").is_null());
        CHECK(covered.at("hlodTier") == 1);
    }

    TEST_CASE("streaming: sources, memory caps, the Edit-mode note and a grid the world does not have")
    {
        dbg::StreamingState state = ringState();
        events::world::StreamingOverlaySource script;
        script.priority = 9;
        script.targetState = world::SectorTargetState::Prefetched;
        events::world::StreamingOverlaySource camera;
        camera.isCamera = true;
        state.ring.sources = {script, camera};
        state.memory.prefetchPoolCap = 4096;

        json out = dbg::streamingJson(state, 0, 64);
        CHECK(column(out.at("sources"), "camera") == json::array({true, false}));
        CHECK(column(out.at("sources"), "target") == json::array({"activated", "prefetched"}));
        CHECK(out.at("memory").at("prefetch").at("cap") == 4096);
        CHECK(out.at("memory").at("hlod").at("cap").is_null());
        CHECK(noteOf(out).empty());

        state.playMode = false;
        state.config.editModeStreaming = false;
        CHECK(contains(noteOf(dbg::streamingJson(state, 0, 64)), "editModeStreaming"));
        state.config.editModeStreaming = true;
        CHECK(noteOf(dbg::streamingJson(state, 0, 64)).empty());

        // The service answers for the primary grid when the world has no grid 3.
        std::string error;
        try
        {
            dbg::streamingJson(state, 3, 64);
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        CHECK(contains(error, "Grid 3 does not exist"));
        CHECK(contains(error, "1 grid(s)"));
    }

    TEST_CASE("navigation: stuck agents first, then moving, then idle")
    {
        json out = dbg::navigationJson(true, movement(), std::nullopt, 32, nameById);
        CHECK(out.at("crowd").at("agents") == 4);
        CHECK(out.at("crowd").at("moving") == 3);
        CHECK(column(out.at("agents"), "entity") == json::array({3, 2, 4, 1}));
        CHECK(column(out.at("agents"), "group") == json::array({3, nullptr, 3, nullptr}));
        const json first = out.at("agents").at("items")[0];
        CHECK(first.at("name") == "E3");
        CHECK(first.at("speed") == 5.0);
        CHECK(first.at("distanceToTarget") == 10.0);
        CHECK(out.at("agents").at("items")[3].at("target").is_null());
        CHECK(out.at("agents").at("items")[3].at("distanceToTarget").is_null());

        // The newest move first; only totals until one group is asked for.
        CHECK(column(out.at("groups"), "id") == json::array({5, 3}));
        const json older = out.at("groups").at("items")[1];
        CHECK(older.at("formation") == "Wedge");
        CHECK(older.at("members") == 2);
        CHECK(older.at("arrived") == 1);
        CHECK(older.at("corridor").at("waypoints") == 3);
        CHECK(older.at("corridor").at("length") == 11.0); // 5 + 6
        CHECK_FALSE(older.at("corridor").contains("points"));
        CHECK_FALSE(older.contains("memberList"));
        CHECK(noteOf(out).empty());

        out = dbg::navigationJson(false, {}, std::nullopt, 32, nameById);
        CHECK(contains(noteOf(out), "Play mode"));
        events::navmesh::NavigationDebugData rebuilding;
        rebuilding.rebuildingCrowd = true;
        CHECK(contains(noteOf(dbg::navigationJson(false, rebuilding, std::nullopt, 32, nameById)), "bake"));
    }

    TEST_CASE("navigation: one group with its members and corridor")
    {
        const json out = dbg::navigationJson(true, movement(), 3, 32, nameById);
        CHECK(out.at("crowd").at("agents") == 4); // the whole crowd
        CHECK(column(out.at("agents"), "entity") == json::array({3, 4}));
        REQUIRE(out.at("groups").at("total") == 1);
        const json group = out.at("groups").at("items")[0];
        const json points = group.at("corridor").at("points");
        CHECK(points.at("total") == 3);
        CHECK(points.at("truncated") == false);
        REQUIRE(points.at("items").size() == 3);
        CHECK(points.at("items")[1] == json::array({3.0, 0.0, 4.0}));
        const json members = group.at("memberList");
        CHECK(members.at("total") == 2);
        CHECK(members.at("truncated") == false);
        REQUIRE(members.at("items").size() == 2);
        CHECK(members.at("items")[1].at("entity") == 4);
        CHECK(members.at("items")[1].at("name") == "E4");
        CHECK(members.at("items")[1].at("arrived") == true);

        std::string error;
        try
        {
            dbg::navigationJson(true, movement(), 9, 32, nameById);
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        CHECK(contains(error, "Group 9 is not moving"));
    }

    TEST_CASE("navigation: max cuts the lists of one group too, and the counts stay whole")
    {
        const json out = dbg::navigationJson(true, movement(), 3, 1, nameById);
        const json group = out.at("groups").at("items")[0];
        CHECK(group.at("members") == 2);
        CHECK(group.at("arrived") == 1);
        CHECK(group.at("corridor").at("waypoints") == 3);
        CHECK(group.at("corridor").at("length") == 11.0);

        const json points = group.at("corridor").at("points");
        CHECK(points.at("total") == 3);
        CHECK(points.at("items") == json::array({json::array({0.0, 0.0, 0.0})}));
        const json members = group.at("memberList");
        CHECK(members.at("total") == 2);
        CHECK(column(members, "entity") == json::array({3}));
        for (const json& list : {out.at("agents"), points, members})
        {
            CHECK(list.at("returned") == 1);
            CHECK(list.at("truncated") == true);
        }
    }

    // ------------------------------------------------------------------
    // The registered tools
    // ------------------------------------------------------------------

    TEST_CASE("the tools' flags, and unknown arguments")
    {
        DebugToolFixture fixture;
        CHECK(fixture.registry.size() == 8);
        for (const char* name : {"vfx_debug_get", "animation_debug_get", "audio_debug_get", "rtt_debug_get",
                                 "streaming_debug_get", "navigation_debug_get", "vfx_debug_set_budget",
                                 "audio_debug_set"})
        {
            CAPTURE(name);
            const mcp::ToolDef& tool = fixture.tool(name);
            CHECK(tool.readOnly == !contains(name, "_set"));
            CHECK_FALSE(tool.destructive);
            CHECK(tool.affinity == mcp::ThreadAffinity::Main);
            CHECK(contains(fixture.failure(name, {{"foo", 1}}), "foo"));
        }
        for (const char* name : {"vfx_debug_get", "audio_debug_get", "rtt_debug_get", "streaming_debug_get",
                                 "navigation_debug_get"})
        {
            CAPTURE(name);
            CHECK(contains(fixture.failure(name, {{"max", 0}}), "max"));
        }
    }

    TEST_CASE("vfx_debug_get and animation_debug_get answer from the engine's queries")
    {
        DebugToolFixture fixture;
        const json out = fixture.callOk("vfx_debug_get", {{"max", 1}});
        CHECK(out.at("playMode") == true);
        CHECK(out.at("instances").at("total") == 2);
        CHECK(column(out.at("instances"), "id") == json::array({2}));
        CHECK(out.at("budget").at("emitters").at("max") == 256);

        CHECK(fixture.callOk("animation_debug_get").at("lastFrame").at("onScreen") == 0);
        fixture.playMode = false;
        CHECK(fixture.callOk("animation_debug_get").at("lastFrame").is_null());
    }

    TEST_CASE("vfx_debug_set_budget sends a new limit once")
    {
        DebugToolFixture fixture;
        json out = fixture.callOk("vfx_debug_set_budget", {{"maxLiveInstances", 32}});
        CHECK(out.at("maxLiveInstances") == 32);
        CHECK(out.at("previous") == 0);
        CHECK(out.at("changed") == true);
        CHECK(noteOf(out).empty());

        out = fixture.callOk("vfx_debug_set_budget", {{"maxLiveInstances", 32}});
        CHECK(out.at("previous") == 32);
        CHECK(out.at("changed") == false);
        CHECK(fixture.limitsSent == std::vector<uint32_t>{32});

        // A limit the emitter pool can never reach does nothing; 0 means no limit and needs no warning.
        CHECK(noteOf(fixture.callOk("vfx_debug_set_budget", {{"maxLiveInstances", 255}})).empty());
        CHECK(contains(noteOf(fixture.callOk("vfx_debug_set_budget", {{"maxLiveInstances", 256}})), "emitter pool"));
        CHECK(noteOf(fixture.callOk("vfx_debug_set_budget", {{"maxLiveInstances", 0}})).empty());
    }

    TEST_CASE("vfx_debug_set_budget refuses what is not a limit, and says when the renderer did not take it")
    {
        DebugToolFixture fixture;
        for (const json& args : {json{{"maxLiveInstances", -1}}, json{{"maxLiveInstances", 2147483648LL}},
                                 json{{"maxLiveInstances", "8"}}, json::object()})
        {
            CAPTURE(args);
            CHECK(contains(fixture.failure("vfx_debug_set_budget", args), "maxLiveInstances"));
        }
        CHECK(fixture.limitsSent.empty());

        fixture.vfxRunning = false;
        CHECK(contains(fixture.failure("vfx_debug_set_budget", {{"maxLiveInstances", 8}}), "not running"));
    }

    TEST_CASE("audio_debug_set moves only the agent's vote")
    {
        DebugToolFixture fixture;
        fixture.capture.editorWindow = true;

        json out = fixture.callOk("audio_debug_set", {{"voiceDebug", true}});
        CHECK(out.at("changed") == true);
        CHECK(out.at("capture") == json{{"on", true}, {"editorWindow", true}, {"agent", true}});
        CHECK(fixture.callOk("audio_debug_set", {{"voiceDebug", true}}).at("changed") == false);

        out = fixture.callOk("audio_debug_set", {{"voiceDebug", false}});
        CHECK(out.at("changed") == true);
        CHECK(out.at("capture") == json{{"on", true}, {"editorWindow", true}, {"agent", false}});

        fixture.capture = {};
        CHECK(contains(fixture.failure("audio_debug_set", {{"voiceDebug", true}}), "No audio device"));
        CHECK(contains(fixture.failure("audio_debug_set", json::object()), "voiceDebug"));
        CHECK(contains(noteOf(fixture.callOk("audio_debug_get")), "No audio device"));
    }

    TEST_CASE("rtt_debug_get finds the component that owns a texture")
    {
        DebugToolFixture fixture;
        fixture.textures = {texture(1, 5), texture(4, 1), texture(9, 1)};
        const json out = fixture.callOk("rtt_debug_get");
        CHECK(column(out.at("textures"), "id") == json::array({4, 9, 1}));
        CHECK(column(out.at("textures"), "entity") == json::array({42, nullptr, nullptr}));
        CHECK(column(out.at("textures"), "name") == json::array({"Entity42", nullptr, nullptr}));
    }

    TEST_CASE("streaming_debug_get asks nothing more without a world")
    {
        DebugToolFixture fixture;
        const json closed = fixture.callOk("streaming_debug_get");
        CHECK(closed.at("worldMode") == false);
        CHECK(contains(noteOf(closed), "No world is open"));
        CHECK(fixture.worldQueries == 0);

        fixture.worldMode = true;
        fixture.ring = ringState().ring;
        const json open = fixture.callOk("streaming_debug_get", {{"max", 2}});
        CHECK(open.at("worldMode") == true);
        CHECK(open.at("sectors").at("returned") == 2);
        CHECK(open.at("sectors").at("total") == 8);

        fixture.gridsAsked.clear();
        CHECK(contains(fixture.failure("streaming_debug_get", {{"grid", 3}}), "Grid 3 does not exist"));
        CHECK(fixture.gridsAsked == std::vector<uint8_t>{3, 3}); // the ring and its limits
        CHECK(contains(fixture.failure("streaming_debug_get", {{"grid", 8}}), "grid"));
    }

    TEST_CASE("navigation_debug_get names the entities and filters by group")
    {
        DebugToolFixture fixture;
        fixture.navigation = movement();
        const json out = fixture.callOk("navigation_debug_get");
        CHECK(column(out.at("agents"), "name") == json::array({"Entity3", "Entity2", "Entity4", nullptr}));

        const json one = fixture.callOk("navigation_debug_get", {{"group", 3}});
        CHECK(one.at("agents").at("total") == 2);
        CHECK(one.at("groups").at("items")[0].at("memberList").at("items")[0].at("name") == "Entity3");
        CHECK(contains(fixture.failure("navigation_debug_get", {{"group", 9}}), "Group 9 is not moving"));
        CHECK(contains(fixture.failure("navigation_debug_get", {{"group", 0}}), "group"));
    }
}
