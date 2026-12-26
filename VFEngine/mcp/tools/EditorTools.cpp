#include "CoreTools.hpp"
#include "../protocol/ArgReader.hpp"
#include "../protocol/McpServer.hpp"
#include "ContentHelpers.hpp"
#include "McpAssetFolder.hpp"
#include "PathSandbox.hpp"
#include "TerrainToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/editor/LogLevelEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "launch/StreamlineLog.hpp"

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace mcp::tools
{
    namespace
    {
        // editor_get_info is a status probe: one unregistered handler should blank
        // its own field rather than fail the whole call.
        template <typename TQuery>
        std::optional<typename TQuery::ResultType> tryQuery(const TQuery& query)
        {
            try
            {
                return events::EventDispatcher::instance().query(query);
            }
            catch (const std::runtime_error&)
            {
                return std::nullopt;
            }
        }

        nlohmann::json projectToJson(const config::ProjectConfig& project)
        {
            nlohmann::json out{
                {"name", project.projectName},
                {"version", project.version},
                {"publisher", project.publisher},
                {"workingDirectory", project.workingDirectory},
                {"startupScene", project.startupScene},
                {"fontFallbackChain", project.fontFallbackChain},
                {"exeIconPath", project.exeIconPath},
                {"schemaVersion", project.schemaVersion.toString()}
            };
            out["inputMapping"] = project.inputMapping.has_value() ? nlohmann::json(*project.inputMapping) : nlohmann::json(nullptr);
            out["engineVersion"] = project.engineVersion.has_value() ? nlohmann::json(*project.engineVersion) : nlohmann::json(nullptr);
            out["lastModified"] = project.lastModified.has_value() ? nlohmann::json(*project.lastModified) : nlohmann::json(nullptr);
            out["pluginApiVersion"] = project.pluginApiVersion.has_value() ? nlohmann::json(*project.pluginApiVersion) : nlohmann::json(nullptr);
            return out;
        }

        void registerEditorGetInfo(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "editor_get_info";
            tool.title = "Editor status";
            tool.description =
                "Snapshot of the editor: loaded project (name, .vfproject path, working directory), current "
                "scene file path (empty = never saved/loaded), mode ('edit' | 'play'), paused flag, selected "
                "entity ids and MCP server info. Call this first to orient yourself. 'log' is the current minimum log "
                "level (logs_set_level changes it); 'streamlineLog' is the level Editor.exe was started with "
                "(--streamline-log <off|default|verbose>) and how many NVIDIA Streamline lines arrived since then.";
            tool.inputSchema = schema::object(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json&) -> ToolResult
            {
                nlohmann::json info = nlohmann::json::object();

                nlohmann::json project = nullptr;
                if (tryQuery(events::project::IsProjectLoadedQuery{}).value_or(false))
                {
                    auto config = tryQuery(events::project::GetCurrentProjectQuery{});
                    auto path = tryQuery(events::project::GetProjectPathQuery{});
                    project = nlohmann::json::object();
                    if (config.has_value() && config->has_value())
                    {
                        project["name"] = (*config)->projectName;
                        project["workingDirectory"] = pathToUtf8(std::filesystem::path((*config)->workingDirectory));
                        project["startupScene"] = (*config)->startupScene;
                    }
                    project["path"] = path.has_value() && path->has_value() ? nlohmann::json(**path) : nlohmann::json(nullptr);
                }
                info["project"] = std::move(project);

                auto scenePath = tryQuery(events::scene::GetCurrentScenePathQuery{});
                info["scenePath"] = scenePath.has_value() ? nlohmann::json(*scenePath) : nlohmann::json(nullptr);

                auto mode = tryQuery(events::editor::GetEditorModeQuery{});
                if (mode.has_value())
                {
                    info["mode"] = *mode == services::EditorMode::Play ? "play" : "edit";
                }
                else
                {
                    info["mode"] = nullptr;
                }
                auto paused = tryQuery(events::editor::IsEditorPausedQuery{});
                info["paused"] = paused.has_value() ? nlohmann::json(*paused) : nlohmann::json(nullptr);

                nlohmann::json selection = nlohmann::json::array();
                if (auto selected = tryQuery(events::scene::GetSelectedEntitiesQuery{}); selected.has_value())
                {
                    for (const services::EntityHandle& handle : *selected)
                    {
                        if (handle.isValid())
                        {
                            selection.push_back(static_cast<uint32_t>(handle.id));
                        }
                    }
                }
                info["selection"] = std::move(selection);

                nlohmann::json logLevel = nullptr;
                if (const auto level = tryQuery(events::editor::GetLogLevelStateQuery{}))
                {
                    logLevel = {
                        {"level", logLevelName(level->effective)},
                        {"sessionOverride", level->sessionOverride}
                    };
                }
                info["log"] = std::move(logLevel);
                // More than 0 messages with "off": one of Streamline's own overrides (SL_LOG_LEVEL) turned its log on.
                info["streamlineLog"] = {
                    {"requested", std::string(launch::streamlineLogLevelName(launch::streamlineLogLevel()))},
                    {"messages", launch::streamlineLogMessageCount()}
                };

                info["mcp"] = {
                    {"server", "vertexforge-editor"},
                    {"protocolVersion", McpServer::latestProtocolVersion},
                    {"conventions", "Entity ids are uint32; vectors are [x,y,z]; rotations are Euler degrees; "
                                    "relative asset/scene paths resolve against the project working directory."}
                };
                return ToolResult::ok(std::move(info));
            };
            registry.add(std::move(tool));
        }

        void registerProjectInfo(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "project_info";
            tool.title = "Project info";
            tool.description =
                "Full configuration of the loaded project: name, version, workingDirectory (the MCP root: "
                "relative paths in every other tool resolve against it), assetFolder (where the project keeps "
                "its assets, relative to workingDirectory: \"\" when it is workingDirectory itself, as in "
                "launcher-created projects, \"assets\" in older projects whose workingDirectory is the project "
                "folder; put asset paths such as ai/<Name>.vfBehaviorTree under it), startupScene, "
                "fontFallbackChain, inputMapping, engineVersion, pluginApiVersion, and the .vfproject path. "
                "Errors when no project is loaded.";
            tool.inputSchema = schema::object(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json&) -> ToolResult
            {
                auto& dispatcher = events::EventDispatcher::instance();
                auto project = dispatcher.query(events::project::GetCurrentProjectQuery{});
                if (!project.has_value())
                {
                    return ToolResult::error("No project is loaded; use project_open");
                }

                nlohmann::json out = projectToJson(*project);
                auto path = dispatcher.query(events::project::GetProjectPathQuery{});
                out["path"] = path.has_value() ? nlohmann::json(*path) : nlohmann::json(nullptr);
                // VK-1721: the one place an agent learns where asset paths go inside the MCP root.
                if (!project->workingDirectory.empty())
                {
                    std::error_code ec;
                    const std::filesystem::path root =
                        std::filesystem::absolute(std::filesystem::path(project->workingDirectory), ec);
                    if (!ec)
                    {
                        out["assetFolder"] = mcpAssetFolderPrefix(root, mcpAssetFolderUnder(root));
                    }
                }
                return ToolResult::ok(std::move(out));
            };
            registry.add(std::move(tool));
        }

        void registerProjectOpen(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "project_open";
            tool.title = "Open project";
            tool.description =
                "Load a .vfproject file and queue its startup scene (same steps as launching Editor.exe with a "
                "project path). A missing startup scene that is a .vfScene inside the project folder is created "
                "first, with a 'Sun' directional light and a primary 'Main Camera' (startupSceneCreated: true). "
                "The current scene is replaced and unsaved changes are lost. The scene load is "
                "deferred to the next frame(s); call scene_get_hierarchy afterwards. Switching projects inside "
                "a running editor is less exercised than a fresh launch - if anything looks stale, restart the "
                "editor with the project path instead. Not allowed in Play mode. Fails, leaving the current "
                "project open, when another editor has the project's folder open (it holds "
                ".vertexforge/editor.lock; logs_read names its pid); on success the lock moves to the new project.";
            tool.inputSchema = schema::object({
                {"path", schema::string("Absolute path to the .vfproject file")}
            }, {"path"});
            tool.destructive = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                ArgReader reader(args);
                std::string path = reader.requireString("path");
                if (path.empty())
                {
                    throw ArgError("argument 'path' must not be empty");
                }

                auto& dispatcher = events::EventDispatcher::instance();
                if (dispatcher.query(events::editor::IsPlayModeQuery{}))
                {
                    return ToolResult::error("Cannot open a project in Play mode; call play_stop first");
                }

                // `path` is the agent's UTF-8; the engine takes narrow path strings. Made absolute
                // like the command-line path (editor/run/Main.cpp), so the project folder is known.
                std::filesystem::path projectPath = pathFromUtf8(path);
                std::error_code ec;
                if (!std::filesystem::is_regular_file(projectPath, ec))
                {
                    return ToolResult::error("Project file not found: " + path);
                }
                if (std::filesystem::path absolutePath = std::filesystem::absolute(projectPath, ec); !ec)
                {
                    projectPath = std::move(absolutePath);
                }

                events::project::LoadProjectCommand loadCommand;
                loadCommand.filePath = projectPath.string();
                if (!dispatcher.execute(loadCommand))
                {
                    return ToolResult::error("Failed to load project '" + path + "' (see logs_read)");
                }

                nlohmann::json out{{"opened", true}, {"path", path}};

                // Same step as EditorHandler::loadProject: queue the startup scene, building it first
                // when it is missing and lies inside the project (VK-1687).
                auto project = dispatcher.query(events::project::GetCurrentProjectQuery{});
                if (project.has_value())
                {
                    out["name"] = project->projectName;
                    out["workingDirectory"] = pathToUtf8(std::filesystem::path(project->workingDirectory));
                }
                const events::scene::StartupSceneResult startup =
                    dispatcher.execute(events::scene::QueueStartupSceneCommand{});
                out["startupSceneQueued"] = startup.queued;
                out["startupSceneCreated"] = startup.created;
                if (!startup.scenePath.empty())
                {
                    out["startupScene"] = pathToUtf8(std::filesystem::path(startup.scenePath));
                }
                if (!startup.warning.empty())
                {
                    out["warning"] = "The project is open, but " + startup.warning;
                }
                return ToolResult::ok(std::move(out));
            };
            registry.add(std::move(tool));
        }
    }

    void registerEditorTools(ToolRegistry& registry, const ToolContext&)
    {
        registerEditorGetInfo(registry);
        registerProjectInfo(registry);
        registerProjectOpen(registry);
    }
}
