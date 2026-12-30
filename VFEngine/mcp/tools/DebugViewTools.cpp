#include "CoreTools.hpp"
#include "DebugViewSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/navmesh/NavmeshEvents.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// VK-1815: debug_view_get / debug_view_set. The views and what each one switches are in DebugViewSupport.
namespace mcp::tools
{
    namespace
    {
        // Wireframe waits for the GPU and rebuilds the scene's pipelines.
        constexpr std::chrono::milliseconds setTimeout{30000};

        bool isPlayMode(events::EventDispatcher& dispatcher)
        {
            return dispatcher.query(events::editor::IsPlayModeQuery{});
        }

        std::string joined(const std::vector<std::string>& items)
        {
            std::string out;
            for (const std::string& item : items)
            {
                if (!out.empty())
                {
                    out += ", ";
                }
                out += item;
            }
            return out;
        }

        bool contains(const std::vector<std::string>& items, std::string_view key)
        {
            return std::find(items.begin(), items.end(), key) != items.end();
        }

        void registerDebugViewGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "debug_view_get";
            tool.title = "Debug views";
            tool.description =
                "Which debug views of the editor are on: the switches of the Debug menu (billboardIcons, "
                "debugRendering, physicsColliders, wireframe, navmesh, worldMask), the viewport's grid, overdraw, the "
                "Render window's shadowDebug, debugDraw (immediate debug lines) and the World Sectors window's "
                "streamingOverlay and sectorDebugDraw. They are session state of the editor, not part of the scene. "
                "'notDrawnInPlay' names the views that Play mode keeps but does not draw. Change them with "
                "debug_view_set.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "debug_view_get");
                auto& dispatcher = events::EventDispatcher::instance();

                nlohmann::json views = debugview::readAll(dispatcher);
                std::vector<std::string> on;
                for (const debugview::ViewDesc& view : debugview::views())
                {
                    if (views[std::string(view.key)].get<bool>())
                    {
                        on.emplace_back(view.key);
                    }
                }

                nlohmann::json out{
                    {"views", std::move(views)},
                    {"playMode", isPlayMode(dispatcher)},
                    {"notDrawnInPlay", debugview::keysNotDrawnInPlay()}
                };
                return reply(std::move(out), on.empty() ? "Debug views on: none" : "Debug views on: " + joined(on));
            };
            registry.add(std::move(tool));
        }

        void registerDebugViewSet(ToolRegistry& registry)
        {
            nlohmann::json properties = nlohmann::json::object();
            for (const debugview::ViewDesc& view : debugview::views())
            {
                properties[std::string(view.key)] = schema::boolean(std::string(view.help));
            }

            ToolDef tool;
            tool.name = "debug_view_set";
            tool.title = "Switch debug views";
            tool.description =
                "Switches debug views of the editor on or off; pass only the views to change. All or nothing: an "
                "unknown key or a value that is no boolean changes nothing. A view that already has the value is "
                "listed in 'unchanged'. Works in Edit and Play mode; session only, not saved with the scene and not "
                "undoable, and the editor's Debug menu follows. The change shows in the next rendered frame: follow "
                "with viewport_screenshot {settleFrames:2} or more. Put a view back when you are done, the person at "
                "the editor sees it too.";
            tool.inputSchema = closedObject(std::move(properties));
            tool.inputSchema["minProperties"] = 1;
            tool.timeout = setTimeout;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                const std::vector<debugview::Request> requests = debugview::parseRequests(args, "debug_view_set");

                auto& dispatcher = events::EventDispatcher::instance();
                const debugview::Outcome outcome = debugview::apply(dispatcher, requests);
                if (outcome.failed())
                {
                    std::string message = "'" + outcome.failedKey + "' could not be set: " + outcome.failure + ". ";
                    message += outcome.notRestored.empty()
                        ? "The views set before it were put back, so nothing changed"
                        : "These views could NOT be put back: " + joined(outcome.notRestored);
                    return ToolResult::error(std::move(message));
                }

                const bool playMode = isPlayMode(dispatcher);
                nlohmann::json warnings = nlohmann::json::array();
                for (const debugview::Request& request : requests)
                {
                    if (!contains(outcome.changed, request.view->key))
                    {
                        continue;
                    }
                    const std::string key(request.view->key);
                    if (playMode && request.view->editOnly)
                    {
                        warnings.push_back("'" + key + "' is kept, but Play mode does not draw it; it shows after "
                                           "play_stop");
                    }
                    if (key == "navmesh" && request.value && !dispatcher.query(events::navmesh::HasNavmeshQuery{}))
                    {
                        warnings.push_back("no navmesh is built, so 'navmesh' shows nothing; run navmesh_bake");
                    }
                }

                nlohmann::json out{
                    {"views", debugview::readAll(dispatcher)},
                    {"changed", outcome.changed},
                    {"unchanged", outcome.unchanged},
                    {"playMode", playMode},
                    {"warnings", std::move(warnings)}
                };
                return reply(std::move(out), outcome.changed.empty()
                                                 ? "No debug view changed"
                                                 : "Debug views changed: " + joined(outcome.changed));
            };
            registry.add(std::move(tool));
        }
    }

    void registerDebugViewTools(ToolRegistry& registry, const ToolContext&)
    {
        registerDebugViewGet(registry);
        registerDebugViewSet(registry);
    }
}
