#include "CoreTools.hpp"
#include "../protocol/ArgReader.hpp"
#include "ContentHelpers.hpp"
#include "EnvironmentToolSupport.hpp"
#include "PathSandbox.hpp"
#include "TerrainToolSupport.hpp"
#include "WorldToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/navmesh/NavmeshAuthoringEvents.hpp"
#include "events/project/ProjectEvents.hpp"
#include "events/render/MaterialEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/volumetric/VolumetricNavEvents.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mcp::tools
{
    namespace
    {
        nlohmann::json entityId(const services::EntityHandle& handle)
        {
            return handle.isValid() ? nlohmann::json(static_cast<uint32_t>(handle.id)) : nlohmann::json(nullptr);
        }

        const char* componentTypeName(services::ComponentTypeId type)
        {
            using services::ComponentTypeId;
            switch (type)
            {
            case ComponentTypeId::None: return "None";
            case ComponentTypeId::Transform: return "Transform";
            case ComponentTypeId::Camera: return "Camera";
            case ComponentTypeId::Name: return "Name";
            case ComponentTypeId::Parent: return "Parent";
            case ComponentTypeId::Children: return "Children";
            case ComponentTypeId::WorldTransform: return "WorldTransform";
            case ComponentTypeId::IBL: return "IBL";
            case ComponentTypeId::Mesh: return "Mesh";
            case ComponentTypeId::DirectionalLight: return "DirectionalLight";
            case ComponentTypeId::PointLight: return "PointLight";
            case ComponentTypeId::SpotLight: return "SpotLight";
            case ComponentTypeId::Material: return "Material";
            case ComponentTypeId::Billboard: return "Billboard";
            case ComponentTypeId::AudioSource2D: return "AudioSource2D";
            case ComponentTypeId::AudioSource3D: return "AudioSource3D";
            case ComponentTypeId::Script: return "Script";
            case ComponentTypeId::Collider: return "Collider";
            case ComponentTypeId::RigidBody: return "RigidBody";
            case ComponentTypeId::Vehicle: return "Vehicle";
            case ComponentTypeId::PhysicsAnimation: return "PhysicsAnimation";
            case ComponentTypeId::Animator: return "Animator";
            case ComponentTypeId::VFX: return "VFX";
            case ComponentTypeId::Text: return "Text";
            case ComponentTypeId::UICanvas: return "UICanvas";
            case ComponentTypeId::UIRect: return "UIRect";
            case ComponentTypeId::UIImage: return "UIImage";
            case ComponentTypeId::UIScroll: return "UIScroll";
            case ComponentTypeId::UILayoutGroup: return "UILayoutGroup";
            case ComponentTypeId::UILabel: return "UILabel";
            case ComponentTypeId::UIButton: return "UIButton";
            case ComponentTypeId::UITextInput: return "UITextInput";
            case ComponentTypeId::UICheckbox: return "UICheckbox";
            case ComponentTypeId::UIDropdown: return "UIDropdown";
            case ComponentTypeId::UITabs: return "UITabs";
            case ComponentTypeId::UISlider: return "UISlider";
            case ComponentTypeId::UIProgressBar: return "UIProgressBar";
            case ComponentTypeId::SocketAttachment: return "SocketAttachment";
            case ComponentTypeId::SocketOverride: return "SocketOverride";
            case ComponentTypeId::NavmeshAgent: return "NavmeshAgent";
            case ComponentTypeId::RenderTexture: return "RenderTexture";
            case ComponentTypeId::Controller: return "Controller";
            case ComponentTypeId::Decal: return "Decal";
            case ComponentTypeId::UIStyle: return "UIStyle";
            case ComponentTypeId::UITooltip: return "UITooltip";
            case ComponentTypeId::UIWindow: return "UIWindow";
            case ComponentTypeId::UIListView: return "UIListView";
            case ComponentTypeId::Terrain: return "Terrain";
            case ComponentTypeId::TerrainTile: return "TerrainTile";
            case ComponentTypeId::BehaviorTree: return "BehaviorTree";
            case ComponentTypeId::NavRoute: return "NavRoute";
            case ComponentTypeId::VolumetricNavVolume: return "VolumetricNavVolume";
            case ComponentTypeId::VolumetricAgent: return "VolumetricAgent";
            }
            return "Unknown";
        }

        // Bookkeeping components every entity carries; listing them is noise.
        bool isStructuralComponent(services::ComponentTypeId type)
        {
            using services::ComponentTypeId;
            return type == ComponentTypeId::Transform || type == ComponentTypeId::Name ||
                type == ComponentTypeId::Parent || type == ComponentTypeId::Children ||
                type == ComponentTypeId::WorldTransform;
        }

        // EntityQueryService::getComponentTypes does not report lights or materials,
        // so ask their services directly. A missing handler means "not present".
        template <typename THasQuery>
        bool hasComponent(const services::EntityHandle& handle)
        {
            try
            {
                THasQuery query;
                query.entity = handle;
                return events::EventDispatcher::instance().query(query);
            }
            catch (const std::runtime_error&)
            {
                return false;
            }
        }

        nlohmann::json componentNames(const services::EntityData& entity)
        {
            nlohmann::json names = nlohmann::json::array();
            for (services::ComponentTypeId type : entity.components)
            {
                if (!isStructuralComponent(type))
                {
                    names.push_back(componentTypeName(type));
                }
            }

            auto appendIfMissing = [&](services::ComponentTypeId type, bool present)
            {
                if (present && !entity.hasComponent(type))
                {
                    names.push_back(componentTypeName(type));
                }
            };
            appendIfMissing(services::ComponentTypeId::DirectionalLight,
                            hasComponent<events::scene::HasDirectionalLightComponentQuery>(entity.handle));
            appendIfMissing(services::ComponentTypeId::PointLight,
                            hasComponent<events::scene::HasPointLightComponentQuery>(entity.handle));
            appendIfMissing(services::ComponentTypeId::SpotLight,
                            hasComponent<events::scene::HasSpotLightComponentQuery>(entity.handle));
            appendIfMissing(services::ComponentTypeId::Material,
                            hasComponent<events::material::HasMaterialComponentQuery>(entity.handle));
            // VK-1844: it has no ComponentTypeId.
            if (hasComponent<events::scene::HasDestructibleComponentQuery>(entity.handle))
            {
                names.push_back("Destructible");
            }
            return names;
        }

        bool isPlayMode()
        {
            return events::EventDispatcher::instance().query(events::editor::IsPlayModeQuery{});
        }

        // Relative paths resolve against the project's working directory (the same
        // base the editor uses for the startup scene); absolute paths pass through.
        // `path` is the agent's UTF-8; engine-side strings (workingDirectory,
        // command file paths) stay narrow like the rest of the engine.
        std::filesystem::path resolveScenePath(const std::string& path)
        {
            std::filesystem::path scenePath = pathFromUtf8(path);
            if (scenePath.is_relative())
            {
                auto project = events::EventDispatcher::instance().query(events::project::GetCurrentProjectQuery{});
                if (!project.has_value() || project->workingDirectory.empty())
                {
                    // Never fall back to the process CWD (the editor's bin folder).
                    throw ArgError("no project is loaded, so '" + path + "' cannot be resolved; pass an absolute path");
                }
                scenePath = std::filesystem::path(project->workingDirectory) / scenePath;
            }
            return scenePath.lexically_normal();
        }

        struct HierarchyBuilder
        {
            std::unordered_map<uint64_t, const services::EntityData*> byId;
            std::unordered_set<uint64_t> visited;
            int maxDepth = -1;
            bool includeTransforms = true;
            std::size_t emitted = 0;

            nlohmann::json node(const services::EntityData& entity, int depth)
            {
                visited.insert(entity.handle.id);
                ++emitted;

                nlohmann::json out{
                    {"id", entityId(entity.handle)},
                    {"name", entity.name},
                    {"active", entity.isActive},
                    {"components", componentNames(entity)}
                };
                if (entity.isActive && !entity.isEffectivelyActive)
                {
                    out["effectivelyActive"] = false;  // an inactive ancestor hides it
                }
                if (includeTransforms)
                {
                    out["position"] = vec3ToJson(entity.localTransform.position);
                    out["rotation"] = vec3ToJson(entity.localTransform.rotation);
                    out["scale"] = vec3ToJson(entity.localTransform.scale);
                }

                // VK-1653: a terrain's tile entities (one per grid tile, up to 1024) are engine
                // bookkeeping the terrain_* tools manage; report how many there are instead of listing them.
                const std::vector<services::EntityHandle>* listed = &entity.children;
                std::vector<services::EntityHandle> nonTileChildren;
                if (entity.hasComponent(services::ComponentTypeId::Terrain))
                {
                    std::size_t tiles = 0;
                    for (const services::EntityHandle& child : entity.children)
                    {
                        auto it = byId.find(child.id);
                        if (it != byId.end() && it->second->hasComponent(services::ComponentTypeId::TerrainTile))
                        {
                            ++tiles;
                        }
                        else
                        {
                            nonTileChildren.push_back(child);
                        }
                    }
                    out["terrainTileCount"] = tiles;
                    listed = &nonTileChildren;
                }

                if (maxDepth >= 0 && depth >= maxDepth)
                {
                    if (!listed->empty())
                    {
                        out["childCount"] = listed->size();
                    }
                    return out;
                }

                nlohmann::json children = nlohmann::json::array();
                for (const services::EntityHandle& child : *listed)
                {
                    auto it = byId.find(child.id);
                    if (it == byId.end() || visited.contains(child.id))
                    {
                        continue;
                    }
                    children.push_back(node(*it->second, depth + 1));
                }
                if (!children.empty())
                {
                    out["children"] = std::move(children);
                }
                return out;
            }
        };

        void registerSceneNew(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "scene_new";
            tool.title = "New scene";
            tool.description =
                "Clear the current scene and start an empty one (default physics/audio/render settings). "
                "Unsaved changes are lost - call scene_save first if needed. Not allowed in Play mode or while a "
                "scene load is in progress.";
            tool.inputSchema = schema::object(nlohmann::json::object());
            tool.destructive = true;
            tool.handler = [](const nlohmann::json&) -> ToolResult
            {
                // Also while a load or play_stop's restore is queued: that one would replace the new scene.
                if (const std::optional<std::string> blocked = env::editBlocker("create a new scene"))
                {
                    return ToolResult::error(*blocked);
                }
                if (!events::EventDispatcher::instance().execute(events::scene::NewSceneCommand{}))
                {
                    return ToolResult::error("NewScene failed (no scene graph)");
                }
                return ToolResult::ok({{"created", true}});
            };
            registry.add(std::move(tool));
        }

        // VK-1660: SaveSceneCommand writes only where the navmesh and each volume's grid live (the root
        // NavmeshComponent, the volumes' bakedRef); the data is in files of their own, which navmesh_bake and
        // volumetric_bake write. Warns about a bake that never reached one. A missing service (tests) or a failing
        // query adds no warning.
        std::vector<std::string> unsavedNavigationWarnings()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            std::vector<std::string> warnings;
            try
            {
                const events::navmesh::NavmeshStatus navmesh =
                    dispatcher.query(events::navmesh::GetNavmeshStatusQuery{});
                if (navmesh.unsavedChanges)
                {
                    warnings.push_back("The navmesh has a bake that was never saved, so this scene file " +
                                       (navmesh.indexPath.empty()
                                            ? std::string("loads without a navmesh")
                                            : "still loads the previous one ('" + navmesh.indexPath + "')") +
                                       ". Run navmesh_bake (it saves what it bakes) or use 'Save Navmesh...' in "
                                       "the editor's Navigation window, then scene_save again");
                }
            }
            catch (const std::exception&)
            {
            }
            try
            {
                for (const services::VolumetricVolumeStatus& volume :
                     dispatcher.query(events::volumetric::ListVolumetricVolumesQuery{}))
                {
                    if (volume.baked && volume.file.empty())
                    {
                        warnings.push_back("Volume " + std::to_string(static_cast<uint32_t>(volume.entity.id)) +
                                           " ('" + volume.name + "') has a bake that was never saved to a "
                                           ".vfVolNav, so this scene file loads it unbaked. Run volumetric_bake on "
                                           "it (it saves what it bakes), then scene_save again");
                    }
                }
            }
            catch (const std::exception&)
            {
            }
            return warnings;
        }

        // VK-1845: what a scene_save that failed halfway did write, as the end of its error, or "".
        std::string alreadyWritten(const nlohmann::json& terrains, const std::string& world)
        {
            std::string out;
            for (const nlohmann::json& terrain : terrains)
            {
                out += (out.empty() ? "" : ", ") + std::string("terrain '") + terrain.at("name").get<std::string>() +
                    "' (" + terrain.at("path").get<std::string>() + ")";
            }
            if (!world.empty())
            {
                out += (out.empty() ? "" : ", ") + world;
            }
            return out.empty() ? out : ". Already written: " + out;
        }

        void registerSceneSave(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "scene_save";
            tool.title = "Save scene";
            tool.description =
                "Save the current scene to a .vfScene file. 'path' is absolute or relative to the project's "
                "working directory; '.vfScene' is appended when there is no extension. Without 'path' the scene "
                "is saved over the file it was last loaded from or saved to (error when it has none). Saving to a new "
                "path makes that file the current one. Not allowed in Play mode or while a scene load is in progress. "
                "In World mode the open world is saved before the scene, as world_save does (saveWorld:false skips that, "
                "and is the only way while an HLOD bake runs); the save is refused while entities of an unloaded sector "
                "are still leaving (world_streaming_status {waitMs}). "
                "Terrain data lives in its own .vfTerrain file, so first "
                "every terrain with unsaved changes is saved (a never-saved one to terrains/<name>.vfTerrain); if any "
                "terrain or the world fails to save, the scene is NOT written. The navmesh and the volumetric volumes' grids live in "
                "files of their own too, which navmesh_bake and volumetric_bake write: a warning names a bake that was "
                "never saved. Returns {saved, path, terrains:[{terrain, name, path, incremental}], world:{path, "
                "sectorsWritten} (null when no world was saved), warnings}.";
            tool.inputSchema = schema::object({
                {"path", schema::string("Target .vfScene path (absolute or project-relative). Optional.")},
                {"saveTerrains", schema::boolean("Save terrains with unsaved changes first. Default true.")},
                {"saveWorld", schema::boolean("In World mode, save the world first. Default true.")}
            });
            // Writing a large terrain takes seconds.
            tool.timeout = std::chrono::milliseconds(300000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                ArgReader reader(args);
                auto& dispatcher = events::EventDispatcher::instance();
                const bool saveTerrains = reader.optBool("saveTerrains", true);
                const bool saveWorld = reader.optBool("saveWorld", true);

                // In Play, and until play_stop's restore has run, this would write the running game state over
                // the authored scene.
                if (const std::optional<std::string> blocked = env::editBlocker("save the scene"))
                {
                    return ToolResult::error(*blocked);
                }

                std::filesystem::path target;
                if (reader.has("path"))
                {
                    std::string path = reader.requireString("path");
                    if (path.empty())
                    {
                        throw ArgError("argument 'path' must not be empty");
                    }
                    target = resolveScenePath(path);
                    if (!target.has_extension())
                    {
                        target += ".vfScene";
                    }
                }
                else
                {
                    std::string current = dispatcher.query(events::scene::GetCurrentScenePathQuery{});
                    if (current.empty())
                    {
                        return ToolResult::error("The scene has no file yet; pass 'path' to choose where to save it");
                    }
                    target = std::filesystem::path(current);
                }

                // VK-1845: what the world refuses is known before anything is written.
                if (isWorldModeActive())
                {
                    const std::string refusal =
                        saveWorld ? worldtool::worldFileStatus(false).saveRefusal : std::string();
                    if (!refusal.empty())
                    {
                        return ToolResult::error("Scene NOT saved, nothing was written: the world cannot be saved now (" +
                                                 refusal + "). saveWorld:false saves the scene without the world.");
                    }
                    if (worldtool::worldStreamingStatus().pendingEntityUnloads > 0)
                    {
                        return ToolResult::error("Scene NOT saved, nothing was written: entities of an unloaded sector are "
                                                 "still alive, and the scene file would keep them, discarded edits "
                                                 "included. " + std::string(worldtool::waitUntilSettled));
                    }
                }

                if (target.has_parent_path())
                {
                    std::error_code ec;
                    std::filesystem::create_directories(target.parent_path(), ec);
                    if (ec)
                    {
                        return ToolResult::error("Cannot create directory '" + pathToUtf8(target.parent_path()) +
                                                 "': " + ec.message());
                    }
                }

                // VK-1653: SaveSceneCommand only records where each terrain lives; its heights, layers and
                // material reference are in the .vfTerrain. Save those first, so the scene written below
                // references files that exist and hold the current terrain.
                TerrainSaveReport terrains;
                if (saveTerrains)
                {
                    terrains = saveUnsavedTerrains();
                    if (!terrains.ok)
                    {
                        return ToolResult::error("Scene NOT saved: " + terrains.error +
                                                 alreadyWritten(terrains.saved, {}));
                    }
                }

                // VK-1845: the world goes first. Its save decides which entities only the scene file keeps, and a scene
                // file must not name a world whose files miss its entities.
                nlohmann::json world = nullptr;
                if (isWorldModeActive() && saveWorld)
                {
                    worldtool::WorldSaveReport report = worldtool::saveOpenWorld();
                    if (!report.ok)
                    {
                        return ToolResult::error(
                            "Scene NOT saved: " + report.error +
                            alreadyWritten(terrains.saved, report.sectorsWritten == 0
                                                               ? std::string()
                                                               : worldtool::countText(report.sectorsWritten, "sector file",
                                                                                      "sector files")));
                    }
                    world = {{"path", report.path}, {"sectorsWritten", report.sectorsWritten}};
                    for (std::string& warning : report.warnings)
                    {
                        terrains.warnings.push_back(std::move(warning));
                    }
                }
                else if (isWorldModeActive())
                {
                    const std::string unsaved = worldtool::unsavedText(worldtool::worldFileStatus(true));
                    if (!unsaved.empty())
                    {
                        terrains.warnings.push_back("The world was not saved: its files miss " + unsaved + ". Run "
                                                    "scene_save without saveWorld:false to write them.");
                    }
                    for (std::string& warning : worldtool::sectorWarnings(worldtool::countRoots()))
                    {
                        terrains.warnings.push_back(std::move(warning));
                    }
                }

                events::scene::SaveSceneCommand command;
                command.filePath = target.string();
                if (!dispatcher.execute(command))
                {
                    return ToolResult::error(
                        "Failed to save scene to '" + pathToUtf8(target) + "' (see logs_read)" +
                        alreadyWritten(terrains.saved, world.is_null()
                                                           ? std::string()
                                                           : "world " + world.at("path").get<std::string>()));
                }
                for (std::string& warning : unsavedNavigationWarnings())
                {
                    terrains.warnings.push_back(std::move(warning));
                }
                return ToolResult::ok({
                    {"saved", true},
                    {"path", pathToUtf8(target)},
                    {"terrains", terrains.saved},
                    {"world", std::move(world)},
                    {"warnings", terrains.warnings}
                });
            };
            registry.add(std::move(tool));
        }

        void registerSceneLoad(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "scene_load";
            tool.title = "Load scene";
            tool.description =
                "Load a .vfScene file, replacing the current scene (unsaved changes are lost). 'path' is "
                "absolute or relative to the project's working directory. The load is DEFERRED: this call only "
                "queues it and returns immediately; the scene is rebuilt over the next frame(s). Afterwards call "
                "scene_get_hierarchy (or editor_get_info and check scenePath) to confirm it finished; entity ids "
                "from the previous scene are invalid. Not allowed in Play mode.";
            tool.inputSchema = schema::object({
                {"path", schema::string("The .vfScene file to load (absolute or project-relative)")}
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
                if (isPlayMode())
                {
                    return ToolResult::error("Cannot load a scene in Play mode; call play_stop first");
                }

                std::filesystem::path target = resolveScenePath(path);
                std::error_code ec;
                if (!std::filesystem::is_regular_file(target, ec))
                {
                    return ToolResult::error("Scene file not found: " + pathToUtf8(target));
                }

                events::scene::LoadSceneCommand command;
                command.filePath = target.string();
                if (!events::EventDispatcher::instance().execute(command))
                {
                    return ToolResult::error("Scene load was rejected for '" + pathToUtf8(target) + "' (see logs_read)");
                }
                return ToolResult::ok({
                    {"queued", true},
                    {"path", pathToUtf8(target)},
                    {"note", "Load completes on a following frame; call scene_get_hierarchy to inspect the result."}
                });
            };
            registry.add(std::move(tool));
        }

        void registerSceneGetHierarchy(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "scene_get_hierarchy";
            tool.title = "Get scene hierarchy";
            tool.description =
                "Return the scene's entity tree. Each node: {id, name, active, components:[type names], "
                "position, rotation (Euler degrees), scale (all LOCAL to the parent), children:[...]}. "
                "'effectivelyActive': false marks an entity hidden by an inactive ancestor; 'childCount' "
                "replaces 'children' where maxDepth cut the tree; a terrain lists 'terrainTileCount' instead of "
                "its tile entities (use the terrain_* tools for terrain). 'root' is the hidden scene root id "
                "(entities without a parent are its children).";
            tool.inputSchema = schema::object({
                {"maxDepth", schema::integer("Maximum depth below the top-level entities to expand (0 = top level only). Default: unlimited.")},
                {"includeTransforms", schema::boolean("Include local position/rotation/scale per entity. Default true.")}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                ArgReader reader(args);
                int64_t maxDepth = reader.optInt("maxDepth", -1);
                if (maxDepth < -1 || maxDepth > 1000)
                {
                    throw ArgError("argument 'maxDepth' must be between 0 and 1000");
                }
                const bool includeTransforms = reader.optBool("includeTransforms", true);
                return ToolResult::ok(buildSceneHierarchy(static_cast<int>(maxDepth), includeTransforms));
            };
            registry.add(std::move(tool));
        }
    }

    nlohmann::json buildSceneHierarchy(int maxDepth, bool includeTransforms)
    {
        services::SceneHierarchyData hierarchy =
            events::EventDispatcher::instance().query(events::scene::GetSceneHierarchyQuery{});

        HierarchyBuilder builder;
        builder.maxDepth = maxDepth;
        builder.includeTransforms = includeTransforms;
        for (const services::EntityData& entity : hierarchy.entities)
        {
            builder.byId.emplace(entity.handle.id, &entity);
        }

        nlohmann::json entities = nlohmann::json::array();
        auto rootIt = builder.byId.find(hierarchy.root.id);
        if (rootIt != builder.byId.end())
        {
            builder.visited.insert(hierarchy.root.id);
            for (const services::EntityHandle& child : rootIt->second->children)
            {
                auto it = builder.byId.find(child.id);
                if (it != builder.byId.end() && !builder.visited.contains(child.id))
                {
                    entities.push_back(builder.node(*it->second, 0));
                }
            }
        }

        return {
            {"root", entityId(hierarchy.root)},
            {"entityCount", hierarchy.entities.empty() ? 0 : hierarchy.entities.size() - 1},
            {"returned", builder.emitted},
            {"entities", std::move(entities)}
        };
    }

    void registerSceneTools(ToolRegistry& registry, const ToolContext&)
    {
        registerSceneNew(registry);
        registerSceneSave(registry);
        registerSceneLoad(registry);
        registerSceneGetHierarchy(registry);
    }
}
