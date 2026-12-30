#include "DebugViewSupport.hpp"
#include "SettingsTable.hpp"
#include "../protocol/ArgReader.hpp"

#include "events/navmesh/NavmeshEvents.hpp"
#include "events/render/DebugDrawEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <array>
#include <cstddef>
#include <exception>
#include <utility>

namespace mcp::tools::debugview
{
    namespace
    {
        // A view that is one Get / Set pair. `field` is the command's flag, so a renamed member or a removed event
        // stops the build here.
        template <typename Query, typename Command, bool Command::* field>
        ViewDesc flag(std::string_view key, std::string_view help, bool editOnly)
        {
            return ViewDesc{
                key, help, editOnly,
                [](events::EventDispatcher& dispatcher) -> bool { return dispatcher.query(Query{}); },
                [](events::EventDispatcher& dispatcher, bool value)
                {
                    Command command;
                    command.*field = value;
                    dispatcher.execute(command);
                }};
        }

        bool readNavmesh(events::EventDispatcher& dispatcher)
        {
            return dispatcher.query(events::render::GetShowNavmeshDebugQuery{});
        }

        // The sequence of Debug > Show Navmesh (MainMenuBar::handleDebug): the flag alone draws nothing, because the
        // overlay draws the debug mesh it was last given.
        void writeNavmesh(events::EventDispatcher& dispatcher, bool show)
        {
            events::render::SetShowNavmeshDebugCommand command;
            command.show = show;
            dispatcher.execute(command);

            if (!show)
            {
                dispatcher.execute(events::render::ClearNavmeshDebugMeshCommand{});
                return;
            }
            if (!dispatcher.query(events::navmesh::HasNavmeshQuery{}))
            {
                return;
            }
            events::navmesh::NavmeshDebugMeshResult mesh =
                dispatcher.query(events::navmesh::GetNavmeshDebugMeshQuery{});
            if (mesh.vertices.empty() || mesh.indices.empty())
            {
                return;
            }
            events::render::UpdateNavmeshDebugMeshCommand update;
            update.vertices = std::move(mesh.vertices);
            update.indices = std::move(mesh.indices);
            dispatcher.execute(update);
        }

        const std::array<ViewDesc, 12>& table()
        {
            namespace er = events::render;
            namespace ed = events::debugdraw;
            namespace ew = events::world;

            static const std::array<ViewDesc, 12> rows{
                flag<er::GetShowBillboardIconsQuery, er::SetShowBillboardIconsCommand,
                     &er::SetShowBillboardIconsCommand::show>(
                    "billboardIcons",
                    "The editor's icons of entities such as lights and cameras (Debug > Show Billboard Icons). Edit "
                    "mode only.",
                    true),
                flag<er::GetShowDebugRenderingQuery, er::SetShowDebugRenderingCommand,
                     &er::SetShowDebugRenderingCommand::show>(
                    "debugRendering",
                    "The editor's shapes: camera frustums, audio spheres, reverb zones, fog volumes, reflection "
                    "probes and UI canvas outlines (Debug > Show Debug Rendering). Edit mode only.",
                    true),
                flag<er::GetShowPhysicsDebugQuery, er::SetShowPhysicsDebugCommand,
                     &er::SetShowPhysicsDebugCommand::show>(
                    "physicsColliders",
                    "Physics collider shapes, terrain colliders included (Debug > Show Physics Colliders).", false),
                flag<er::GetShowWireframeQuery, er::SetShowWireframeCommand, &er::SetShowWireframeCommand::show>(
                    "wireframe",
                    "Wireframe drawing of the scene (Debug > Show Wireframe). A change waits for the GPU and rebuilds "
                    "pipelines, so the call takes a moment.",
                    false),
                ViewDesc{"navmesh",
                         "The navmesh overlay (Debug > Show Navmesh). Switching it on uploads the navmesh as it is "
                         "now; switch it off and on again to see a navmesh that changed since.",
                         false, &readNavmesh, &writeNavmesh},
                flag<er::GetWorldMaskDebugEnabledQuery, er::SetWorldMaskDebugEnabledCommand,
                     &er::SetWorldMaskDebugEnabledCommand::enabled>(
                    "worldMask",
                    "true (the normal state): a plugin's world mask, such as fog of war, is applied. false: it is "
                    "forced off (Debug > Disable World Mask).",
                    false),
                flag<er::GetShowGridQuery, er::SetShowGridCommand, &er::SetShowGridCommand::show>(
                    "grid", "The editor's ground grid (viewport toolbar). Edit mode only.", true),
                flag<er::GetShowOverdrawQuery, er::SetShowOverdrawCommand, &er::SetShowOverdrawCommand::show>(
                    "overdraw",
                    "The overdraw view. It replaces the viewport's view mode while it is on and puts the earlier one "
                    "back when it is switched off.",
                    false),
                flag<er::GetShowShadowDebugQuery, er::SetShowShadowDebugCommand,
                     &er::SetShowShadowDebugCommand::show>(
                    "shadowDebug", "The shadow debug drawing of the Render window. Edit mode only.", true),
                flag<ed::GetDebugDrawEnabledQuery, ed::SetDebugDrawEnabledCommand,
                     &ed::SetDebugDrawEnabledCommand::enabled>(
                    "debugDraw",
                    "Immediate debug lines, boxes and spheres, such as what scripts draw and the sector bounds. false "
                    "drops all of them.",
                    false),
                flag<ew::GetStreamingOverlayVisibleQuery, ew::SetStreamingOverlayVisibleCommand,
                     &ew::SetStreamingOverlayVisibleCommand::visible>(
                    "streamingOverlay",
                    "The world streaming overlay of the editor's ViewPort panel (World Sectors window). The panel "
                    "draws it over the image, so viewport_screenshot does not show it: read streaming_debug_get.",
                    false),
                flag<ew::GetSectorDebugDrawQuery, ew::SetSectorDebugDrawCommand,
                     &ew::SetSectorDebugDrawCommand::enabled>(
                    "sectorDebugDraw",
                    "The bounds of the world's sectors as debug lines (World Sectors window). Needs an open world "
                    "and debugDraw.",
                    false),
            };
            return rows;
        }

        std::string keyList()
        {
            std::string out;
            for (const ViewDesc& view : table())
            {
                if (!out.empty())
                {
                    out += ", ";
                }
                out += view.key;
            }
            return out;
        }

        struct Written
        {
            const ViewDesc* view;
            bool previous;
        };

        // The last one first: overdraw puts back the view mode it found, so the order of the writes is undone.
        void rollBack(events::EventDispatcher& dispatcher, const std::vector<Written>& written, Outcome& outcome)
        {
            for (auto it = written.rbegin(); it != written.rend(); ++it)
            {
                try
                {
                    it->view->write(dispatcher, it->previous);
                }
                catch (const std::exception& e)
                {
                    outcome.notRestored.push_back(std::string(it->view->key) + " (" + e.what() + ")");
                }
            }
        }
    }

    std::span<const ViewDesc> views()
    {
        return table();
    }

    const ViewDesc* findView(std::string_view key)
    {
        for (const ViewDesc& view : table())
        {
            if (view.key == key)
            {
                return &view;
            }
        }
        return nullptr;
    }

    std::vector<Request> parseRequests(const nlohmann::json& args, std::string_view toolName)
    {
        const std::string tool(toolName);
        if (!args.is_null() && !args.is_object())
        {
            throw ArgError("the arguments of " + tool + " must be an object");
        }

        // Every key before any value: one unknown key refuses the whole call.
        if (args.is_object())
        {
            for (auto it = args.begin(); it != args.end(); ++it)
            {
                if (findView(it.key()) == nullptr)
                {
                    throw ArgError("unknown argument '" + it.key() + "' for " + tool + "; valid arguments: " +
                                   keyList());
                }
            }
        }

        std::vector<Request> requests;
        if (args.is_object())
        {
            for (const ViewDesc& view : table())
            {
                const auto found = args.find(std::string(view.key));
                if (found != args.end())
                {
                    requests.push_back(Request{&view, env::requireBool(*found, view.key)});
                }
            }
        }
        if (requests.empty())
        {
            throw ArgError(tool + " needs at least one view to set; valid arguments: " + keyList());
        }
        return requests;
    }

    nlohmann::json readAll(events::EventDispatcher& dispatcher)
    {
        nlohmann::json out = nlohmann::json::object();
        for (const ViewDesc& view : table())
        {
            out[std::string(view.key)] = view.read(dispatcher);
        }
        return out;
    }

    Outcome apply(events::EventDispatcher& dispatcher, const std::vector<Request>& requests)
    {
        std::vector<bool> before;
        before.reserve(requests.size());
        for (const Request& request : requests)
        {
            before.push_back(request.view->read(dispatcher));
        }

        Outcome outcome;
        std::vector<Written> written;
        written.reserve(requests.size());
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            const Request& request = requests[i];
            const bool previous = before[i];
            std::string key(request.view->key);
            if (previous == request.value)
            {
                outcome.unchanged.push_back(std::move(key));
                continue;
            }

            try
            {
                request.view->write(dispatcher, request.value);
            }
            catch (const std::exception& e)
            {
                outcome.failedKey = key;
                outcome.failure = e.what();

                // The write may have got half way: the navmesh flag is set before its mesh is read. It is written
                // back only when it really changed, because writing an overdraw that is off resets the view mode.
                try
                {
                    if (request.view->read(dispatcher) != previous)
                    {
                        written.push_back(Written{request.view, previous});
                    }
                }
                catch (const std::exception& readError)
                {
                    outcome.notRestored.push_back(key + " (its state could not be read: " + readError.what() + ")");
                }

                rollBack(dispatcher, written, outcome);
                outcome.changed.clear();
                outcome.unchanged.clear();
                return outcome;
            }

            written.push_back(Written{request.view, previous});
            outcome.changed.push_back(std::move(key));
        }
        return outcome;
    }

    std::vector<std::string> keysNotDrawnInPlay()
    {
        std::vector<std::string> out;
        for (const ViewDesc& view : table())
        {
            if (view.editOnly)
            {
                out.emplace_back(view.key);
            }
        }
        return out;
    }
}
