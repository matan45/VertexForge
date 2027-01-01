#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "tools/DebugViewSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/navmesh/NavmeshEvents.hpp"
#include "events/render/DebugDrawEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "impl/render/OverdrawView.hpp"

#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// VK-1815: debug_view_get / debug_view_set over fake engine handlers. The fake overdraw handler keeps the view mode with
// the class that EditorRenderServiceImpl uses (VK-1989).

namespace
{
    namespace er = events::render;
    using nlohmann::json;

    using services::OverdrawView;

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    struct Fixture
    {
        DispatcherScope dispatcherScope;
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;

        // The engine's flags by the key of their view, with the editor's values at start.
        std::map<std::string, bool> flags{
            {"billboardIcons", true}, {"debugRendering", true}, {"physicsColliders", false}, {"wireframe", false},
            {"navmesh", false},       {"worldMask", true},      {"grid", true},              {"overdraw", false},
            {"shadowDebug", false},   {"debugDraw", true},      {"streamingOverlay", false}, {"sectorDebugDraw", false}};
        const std::map<std::string, bool> flagsAtStart = flags;

        // Every Set command that reached a handler, in order, as "key=true" / "key=false".
        std::vector<std::string> writes;
        int reads = 0;
        // The Set command of this key throws before it changes anything.
        std::string throwOnWrite;

        bool playMode = false;

        // Overdraw, as the editor's handler keeps it.
        std::uint32_t viewMode = 3;
        OverdrawView overdrawView;

        // Navmesh overlay.
        bool hasNavmesh = true;
        bool meshQueryThrows = false;
        int meshUploads = 0;
        std::size_t uploadedVertices = 0;
        int meshClears = 0;

        template <typename Query, typename Command, bool Command::* field>
        void registerPair(const std::string& key)
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.registerQueryHandler<Query>([this, key](const Query&)
            {
                ++reads;
                return key == "overdraw" ? OverdrawView::isOn(viewMode) : flags.at(key);
            });
            dispatcher.registerCommandHandler<Command>([this, key](const Command& command)
            {
                const bool value = command.*field;
                writes.push_back(key + (value ? "=true" : "=false"));
                if (throwOnWrite == key)
                {
                    throw std::runtime_error("the " + key + " handler failed");
                }
                flags[key] = value;
                if (key == "overdraw")
                {
                    viewMode = overdrawView.switchTo(value, viewMode).value_or(viewMode);
                }
            });
        }

        Fixture()
        {
            namespace ed = events::debugdraw;
            namespace ew = events::world;

            registerPair<er::GetShowBillboardIconsQuery, er::SetShowBillboardIconsCommand,
                         &er::SetShowBillboardIconsCommand::show>("billboardIcons");
            registerPair<er::GetShowDebugRenderingQuery, er::SetShowDebugRenderingCommand,
                         &er::SetShowDebugRenderingCommand::show>("debugRendering");
            registerPair<er::GetShowPhysicsDebugQuery, er::SetShowPhysicsDebugCommand,
                         &er::SetShowPhysicsDebugCommand::show>("physicsColliders");
            registerPair<er::GetShowWireframeQuery, er::SetShowWireframeCommand, &er::SetShowWireframeCommand::show>(
                "wireframe");
            registerPair<er::GetShowNavmeshDebugQuery, er::SetShowNavmeshDebugCommand,
                         &er::SetShowNavmeshDebugCommand::show>("navmesh");
            registerPair<er::GetWorldMaskDebugEnabledQuery, er::SetWorldMaskDebugEnabledCommand,
                         &er::SetWorldMaskDebugEnabledCommand::enabled>("worldMask");
            registerPair<er::GetShowGridQuery, er::SetShowGridCommand, &er::SetShowGridCommand::show>("grid");
            registerPair<er::GetShowOverdrawQuery, er::SetShowOverdrawCommand, &er::SetShowOverdrawCommand::show>(
                "overdraw");
            registerPair<er::GetShowShadowDebugQuery, er::SetShowShadowDebugCommand,
                         &er::SetShowShadowDebugCommand::show>("shadowDebug");
            registerPair<ed::GetDebugDrawEnabledQuery, ed::SetDebugDrawEnabledCommand,
                         &ed::SetDebugDrawEnabledCommand::enabled>("debugDraw");
            registerPair<ew::GetStreamingOverlayVisibleQuery, ew::SetStreamingOverlayVisibleCommand,
                         &ew::SetStreamingOverlayVisibleCommand::visible>("streamingOverlay");
            registerPair<ew::GetSectorDebugDrawQuery, ew::SetSectorDebugDrawCommand,
                         &ew::SetSectorDebugDrawCommand::enabled>("sectorDebugDraw");

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.registerQueryHandler<events::editor::IsPlayModeQuery>(
                [this](const events::editor::IsPlayModeQuery&) { return playMode; });
            dispatcher.registerQueryHandler<events::navmesh::HasNavmeshQuery>(
                [this](const events::navmesh::HasNavmeshQuery&) { return hasNavmesh; });
            dispatcher.registerQueryHandler<events::navmesh::GetNavmeshDebugMeshQuery>(
                [this](const events::navmesh::GetNavmeshDebugMeshQuery&)
                {
                    if (meshQueryThrows)
                    {
                        throw std::runtime_error("the navmesh is being baked");
                    }
                    events::navmesh::NavmeshDebugMeshResult mesh;
                    mesh.vertices = {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
                    mesh.indices = {0, 1, 2};
                    return mesh;
                });
            dispatcher.registerCommandHandler<er::UpdateNavmeshDebugMeshCommand>(
                [this](const er::UpdateNavmeshDebugMeshCommand& command)
                {
                    ++meshUploads;
                    uploadedVertices = command.vertices.size();
                });
            dispatcher.registerCommandHandler<er::ClearNavmeshDebugMeshCommand>(
                [this](const er::ClearNavmeshDebugMeshCommand&) { ++meshClears; });

            mcp::tools::registerDebugViewTools(registry, mcp::tools::ToolContext{queue});
        }

        const mcp::ToolDef& tool(const std::string& name) const
        {
            const auto found = registry.find(name);
            REQUIRE_MESSAGE(found.get() != nullptr, "missing tool " << name);
            return *found;
        }

        // Both tools are Main tools, and the test thread is the editor main thread.
        mcp::ToolResult call(const std::string& name, const json& args)
        {
            const mcp::ToolDef& def = tool(name);
            REQUIRE(def.affinity == mcp::ThreadAffinity::Main);
            return def.handler(args);
        }

        json ok(const std::string& name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            REQUIRE_MESSAGE(!result.isError, result.text);
            return result.structured;
        }

        std::string refused(const std::string& name, const json& args)
        {
            const mcp::ToolResult result = call(name, args);
            REQUIRE(result.isError);
            return result.text;
        }
    };

    bool contains(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }

    std::vector<std::string> strings(const json& array)
    {
        return array.get<std::vector<std::string>>();
    }
}

TEST_SUITE("MCP debug view tools")
{
    TEST_CASE("the table has the twelve views of the story, each once")
    {
        const std::vector<std::string> expected{
            "billboardIcons", "debugRendering", "physicsColliders", "wireframe",        "navmesh",
            "worldMask",      "grid",           "overdraw",         "shadowDebug",      "debugDraw",
            "streamingOverlay", "sectorDebugDraw"};

        std::vector<std::string> keys;
        for (const mcp::tools::debugview::ViewDesc& view : mcp::tools::debugview::views())
        {
            keys.emplace_back(view.key);
            CHECK_FALSE(view.help.empty());
            CHECK((view.read != nullptr));
            CHECK((view.write != nullptr));
            CHECK((mcp::tools::debugview::findView(view.key) == &view));
        }
        CHECK(keys == expected);
        CHECK(std::set<std::string>(keys.begin(), keys.end()).size() == keys.size());
        CHECK((mcp::tools::debugview::findView("nope") == nullptr));
        CHECK(mcp::tools::debugview::keysNotDrawnInPlay() ==
              std::vector<std::string>{"billboardIcons", "debugRendering", "grid", "shadowDebug"});
    }

    TEST_CASE("the tools, their thread, their hints and their closed schemas")
    {
        Fixture f;
        CHECK(f.registry.size() == 2);

        const mcp::ToolDef& get = f.tool("debug_view_get");
        CHECK(get.affinity == mcp::ThreadAffinity::Main);
        CHECK(get.readOnly);
        CHECK_FALSE(get.destructive);
        CHECK(get.inputSchema["additionalProperties"] == false);
        CHECK(get.inputSchema["properties"].empty());

        const mcp::ToolDef& set = f.tool("debug_view_set");
        CHECK(set.affinity == mcp::ThreadAffinity::Main);
        CHECK_FALSE(set.readOnly);
        CHECK_FALSE(set.destructive);
        CHECK(set.timeout == std::chrono::milliseconds(30000));
        CHECK(set.inputSchema["additionalProperties"] == false);
        CHECK(set.inputSchema["minProperties"] == 1);
        CHECK(set.inputSchema["properties"].size() == mcp::tools::debugview::views().size());
        for (const mcp::tools::debugview::ViewDesc& view : mcp::tools::debugview::views())
        {
            const std::string key(view.key);
            CAPTURE(key);
            REQUIRE(set.inputSchema["properties"].contains(key));
            CHECK(set.inputSchema["properties"][key]["type"] == "boolean");
        }

        CHECK_THROWS_AS(f.call("debug_view_get", {{"surprise", 1}}), mcp::ArgError);
        CHECK(f.reads == 0);
        CHECK(f.writes.empty());
    }

    TEST_CASE("the core tools include both")
    {
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry tools;
        mcp::tools::registerCoreTools(tools, queue);
        CHECK(tools.find("debug_view_get").get() != nullptr);
        CHECK(tools.find("debug_view_set").get() != nullptr);
    }

    TEST_CASE("debug_view_get reports every view and writes nothing")
    {
        Fixture f;
        f.flags["wireframe"] = true;
        f.flags["grid"] = false;

        const json out = f.ok("debug_view_get", json::object());
        REQUIRE(out["views"].size() == f.flags.size());
        for (const auto& [key, value] : f.flags)
        {
            CAPTURE(key);
            REQUIRE(out["views"].contains(key));
            CHECK(out["views"][key] == value);
        }
        CHECK(out["playMode"] == false);
        CHECK(strings(out["notDrawnInPlay"]) ==
              std::vector<std::string>{"billboardIcons", "debugRendering", "grid", "shadowDebug"});
        CHECK(f.writes.empty());

        f.playMode = true;
        CHECK(f.ok("debug_view_get", nullptr)["playMode"] == true);
    }

    TEST_CASE("every key goes through its own pair and touches no other")
    {
        for (const mcp::tools::debugview::ViewDesc& view : mcp::tools::debugview::views())
        {
            const std::string key(view.key);
            CAPTURE(key);
            Fixture f;
            const bool target = !f.flagsAtStart.at(key);

            const json out = f.ok("debug_view_set", {{key, target}});

            CHECK(f.writes == std::vector<std::string>{key + (target ? "=true" : "=false")});
            for (const auto& [other, value] : f.flagsAtStart)
            {
                CAPTURE(other);
                CHECK(f.flags.at(other) == (other == key ? target : value));
            }
            CHECK(strings(out["changed"]) == std::vector<std::string>{key});
            CHECK(out["unchanged"].empty());
            CHECK(out["views"][key] == target);
            CHECK(out["views"].size() == f.flags.size());
        }
    }

    TEST_CASE("an unknown key, a value that is no boolean or no view at all changes and reads nothing")
    {
        Fixture f;
        CHECK_THROWS_AS(f.call("debug_view_set", {{"wireframe", true}, {"bogus", true}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", {{"grid", "yes"}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", {{"wireframe", true}, {"grid", 1}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", {{"wireframe", nullptr}}), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", json::object()), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", nullptr), mcp::ArgError);
        CHECK_THROWS_AS(f.call("debug_view_set", json::array({true})), mcp::ArgError);

        CHECK(f.reads == 0);
        CHECK(f.writes.empty());
        CHECK(f.flags == f.flagsAtStart);
    }

    TEST_CASE("the error for an unknown key names it and the valid ones")
    {
        Fixture f;
        try
        {
            f.call("debug_view_set", {{"wireFrame", true}});
            FAIL("no error");
        }
        catch (const mcp::ArgError& e)
        {
            const std::string text = e.what();
            CHECK(contains(text, "'wireFrame'"));
            CHECK(contains(text, "wireframe"));
            CHECK(contains(text, "sectorDebugDraw"));
        }
    }

    TEST_CASE("a view that already has the value is not written")
    {
        Fixture f;
        const json out = f.ok("debug_view_set", {{"wireframe", false}, {"grid", false}, {"debugDraw", true}});
        CHECK(f.writes == std::vector<std::string>{"grid=false"});
        CHECK(strings(out["changed"]) == std::vector<std::string>{"grid"});
        CHECK(strings(out["unchanged"]) == std::vector<std::string>{"wireframe", "debugDraw"});

        f.writes.clear();
        const json again = f.ok("debug_view_set", {{"grid", false}});
        CHECK(f.writes.empty());
        CHECK(again["changed"].empty());
        CHECK(strings(again["unchanged"]) == std::vector<std::string>{"grid"});
    }

    TEST_CASE("overdraw keeps the view mode it found")
    {
        Fixture f;
        REQUIRE(f.viewMode == 3);

        f.ok("debug_view_set", {{"overdraw", false}});
        CHECK(f.viewMode == 3);

        f.ok("debug_view_set", {{"overdraw", true}});
        CHECK(f.viewMode == OverdrawView::viewMode);

        f.ok("debug_view_set", {{"overdraw", true}});
        CHECK(f.viewMode == OverdrawView::viewMode);

        f.ok("debug_view_set", {{"overdraw", false}});
        CHECK(f.viewMode == 3);
        CHECK(f.writes == std::vector<std::string>{"overdraw=true", "overdraw=false"});
    }

    TEST_CASE("VK-1989: a view mode that the user picks while overdraw is on wins")
    {
        Fixture f;
        f.ok("debug_view_set", {{"overdraw", true}});
        f.viewMode = 5;

        CHECK(f.ok("debug_view_get", json::object())["views"]["overdraw"] == false);
        f.writes.clear();
        f.ok("debug_view_set", {{"overdraw", false}});
        CHECK(f.writes.empty());
        CHECK(f.viewMode == 5);
    }

    TEST_CASE("VK-1989: the overdraw view goes back to the mode it replaced, and changes nothing twice")
    {
        OverdrawView view;
        CHECK(view.switchTo(false, 3) == std::nullopt); // off already: the user's mode stays

        CHECK(view.switchTo(true, 3) == OverdrawView::viewMode);
        CHECK(view.switchTo(true, OverdrawView::viewMode) == std::nullopt); // does not remember itself
        CHECK(view.switchTo(false, OverdrawView::viewMode) == 3u);

        CHECK(view.switchTo(true, 7) == OverdrawView::viewMode);
        CHECK(view.switchTo(false, 5) == std::nullopt); // the user picked another mode meanwhile
        CHECK(view.switchTo(true, 5) == OverdrawView::viewMode);
        CHECK(view.switchTo(false, OverdrawView::viewMode) == 5u);
    }

    TEST_CASE("VK-1989: the editor's overdraw switch follows the renderer's view mode")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        std::string code = repo_scan::stripComments(repo_scan::readFile(
            *root / "VFEngine" / "services" / "impl" / "render" / "EditorRenderServiceViewport.cpp"));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        CHECK(code.find("overdrawView.switchTo(cmd.show,offScreenProvider->getViewMode())") != std::string::npos);
        CHECK(code.find("returnoffScreenProvider&&OverdrawView::isOn(offScreenProvider->getViewMode());") !=
              std::string::npos);
    }

    TEST_CASE("a setter that throws puts the earlier views back, the last one first")
    {
        Fixture f;
        f.throwOnWrite = "grid";

        const std::string text = f.refused(
            "debug_view_set",
            {{"debugDraw", false}, {"grid", false}, {"wireframe", true}, {"billboardIcons", false}});

        // Table order: billboardIcons, wireframe, grid (throws); debugDraw is never reached.
        CHECK(f.writes == std::vector<std::string>{"billboardIcons=false", "wireframe=true", "grid=false",
                                                   "wireframe=false", "billboardIcons=true"});
        CHECK(f.flags == f.flagsAtStart);
        CHECK(contains(text, "'grid'"));
        CHECK(contains(text, "the grid handler failed"));
        CHECK(contains(text, "nothing changed"));
    }

    TEST_CASE("a view whose write failed half way is put back too")
    {
        Fixture f;
        f.meshQueryThrows = true;

        const std::string text = f.refused("debug_view_set", {{"wireframe", true}, {"navmesh", true}});

        // The navmesh flag was already set when its mesh could not be read.
        CHECK(f.writes == std::vector<std::string>{"wireframe=true", "navmesh=true", "navmesh=false",
                                                   "wireframe=false"});
        CHECK(f.flags == f.flagsAtStart);
        CHECK(f.meshUploads == 0);
        CHECK(f.meshClears == 1);
        CHECK(contains(text, "'navmesh'"));
        CHECK(contains(text, "the navmesh is being baked"));
    }

    TEST_CASE("a view that cannot be put back is named")
    {
        Fixture f;
        // The second write of wireframe (the roll back) fails as well.
        f.throwOnWrite = "grid";
        auto& dispatcher = events::EventDispatcher::instance();
        int wireframeWrites = 0;
        dispatcher.registerCommandHandler<er::SetShowWireframeCommand>(
            [&f, &wireframeWrites](const er::SetShowWireframeCommand& command)
            {
                if (++wireframeWrites > 1)
                {
                    throw std::runtime_error("device lost");
                }
                f.flags["wireframe"] = command.show;
            });

        const std::string text = f.refused("debug_view_set", {{"wireframe", true}, {"grid", false}});
        CHECK(contains(text, "could NOT be put back"));
        CHECK(contains(text, "wireframe (device lost)"));
        CHECK(f.flags.at("wireframe") == true);
    }

    TEST_CASE("navmesh uploads the mesh when it is switched on and clears it when it is switched off")
    {
        Fixture f;
        const json on = f.ok("debug_view_set", {{"navmesh", true}});
        CHECK(f.flags.at("navmesh") == true);
        CHECK(f.meshUploads == 1);
        CHECK(f.uploadedVertices == 3);
        CHECK(f.meshClears == 0);
        CHECK(on["warnings"].empty());

        const json off = f.ok("debug_view_set", {{"navmesh", false}});
        CHECK(f.flags.at("navmesh") == false);
        CHECK(f.meshUploads == 1);
        CHECK(f.meshClears == 1);
        CHECK(off["warnings"].empty());
    }

    TEST_CASE("navmesh without a built navmesh sets the flag and warns")
    {
        Fixture f;
        f.hasNavmesh = false;
        const json out = f.ok("debug_view_set", {{"navmesh", true}});
        CHECK(f.flags.at("navmesh") == true);
        CHECK(f.meshUploads == 0);
        REQUIRE(out["warnings"].size() == 1);
        CHECK(contains(out["warnings"][0].get<std::string>(), "navmesh_bake"));
    }

    TEST_CASE("Play mode warns about a changed view that it does not draw")
    {
        Fixture f;
        f.playMode = true;

        const json out = f.ok("debug_view_set", {{"grid", false}, {"wireframe", true}, {"shadowDebug", false}});
        CHECK(out["playMode"] == true);
        // grid changed and is not drawn; wireframe is drawn; shadowDebug did not change.
        REQUIRE(out["warnings"].size() == 1);
        CHECK(contains(out["warnings"][0].get<std::string>(), "'grid'"));

        f.playMode = false;
        CHECK(f.ok("debug_view_set", {{"grid", true}})["warnings"].empty());
    }
}
