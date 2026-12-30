#include "DestructionToolSupport.hpp"
#include "CoreTools.hpp"
#include "ImportAnnouncer.hpp"
#include "PathSandbox.hpp"
#include "SettingsTable.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"

#include "asset/AssetMetadataSerializer.hpp"
#include "asset/AssetPathMatch.hpp"
#include "asset/FractureInfo.hpp"
#include "controllers/Import.hpp"
#include "print/Log.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "types/FracturedMeshPath.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

// VK-1844: destruction_fracture_mesh. A Worker tool: Import::fractureMesh reads, breaks and writes on the
// connection's own thread, announced like every other import.
namespace mcp::tools
{
    namespace
    {
        namespace fs = std::filesystem;
        using OptionDesc = import::ImportOptionDesc;
        using OptionValues = std::map<std::string, importConfig::ImportOptionValue>;

        // An argument that sets one of the mesh importer's fracture options, whose type, range and default it takes.
        struct FractureArg
        {
            const char* name;
            const char* optionKey;
            const char* help;
        };

        constexpr std::array<FractureArg, 7> fractureArgs{{
            {"fragmentCount", "fractureFragmentCount", "Pieces to aim for; a cell without geometry gives no piece"},
            {"distribution", "fractureSeedDistribution",
             "Uniform: similar sizes. Clustered: small pieces around a few points"},
            {"seed", "fractureRandomSeed", "Same seed and settings = same pieces"},
            {"innerUVScale", "fractureInnerUVScale", "Texture scale on the broken faces"},
            {"convexHulls", "fractureConvexHulls", "A convex collider per piece"},
            {"clusterCount", "fractureClusterCount", "Clustered only: points the pieces gather around"},
            {"clusterRadius", "fractureClusterRadius", "Clustered only: cluster size, a fraction of the mesh size"}
        }};

        struct BoundArg
        {
            FractureArg arg;
            OptionDesc option;
        };

        std::vector<BoundArg> bindArgs()
        {
            const std::vector<OptionDesc> options = controllers::Import::optionsForExtension("obj");
            std::vector<BoundArg> bound;
            for (const FractureArg& arg : fractureArgs)
            {
                for (const OptionDesc& option : options)
                {
                    if (option.key == arg.optionKey)
                    {
                        bound.push_back({arg, option});
                    }
                }
            }
            return bound;
        }

        // The importer's way to say "any 32-bit value" (a seed): an Int option without a range.
        bool isSeed(const OptionDesc& option)
        {
            return option.type == OptionDesc::Type::Int && option.minValue == option.maxValue;
        }

        nlohmann::json reportedValue(const OptionDesc& option, const importConfig::ImportOptionValue& value)
        {
            switch (option.type)
            {
            case OptionDesc::Type::Bool:
                return std::get<bool>(value);
            case OptionDesc::Type::Float:
                return env::floatJson(std::get<float>(value));
            case OptionDesc::Type::Enum:
                return option.enumNames.at(static_cast<std::size_t>(std::get<int32_t>(value)));
            case OptionDesc::Type::Int:
                break;
            }
            const int32_t number = std::get<int32_t>(value);
            return isSeed(option) ? nlohmann::json(static_cast<uint32_t>(number)) : nlohmann::json(number);
        }

        nlohmann::json argSchema(const BoundArg& bound)
        {
            const OptionDesc& option = bound.option;
            const std::string help =
                std::string(bound.arg.help) + " (default " + reportedValue(option, option.defaultValue).dump() + ")";
            switch (option.type)
            {
            case OptionDesc::Type::Bool:
                return schema::boolean(help);
            case OptionDesc::Type::Enum:
                return schema::enumString(help, option.enumNames);
            case OptionDesc::Type::Float:
                return {{"type", "number"},
                        {"minimum", env::floatJson(option.minValue)},
                        {"maximum", env::floatJson(option.maxValue)},
                        {"description", help}};
            case OptionDesc::Type::Int:
                break;
            }
            return isSeed(option) ? schema::integerRange(help, 0, std::numeric_limits<uint32_t>::max())
                                  : schema::integerRange(help, static_cast<int64_t>(option.minValue),
                                                         static_cast<int64_t>(option.maxValue));
        }

        importConfig::ImportOptionValue readArg(const ArgReader& reader, const BoundArg& bound)
        {
            const char* name = bound.arg.name;
            const OptionDesc& option = bound.option;
            if (!reader.has(name))
            {
                return option.defaultValue;
            }
            switch (option.type)
            {
            case OptionDesc::Type::Bool:
                return reader.requireBool(name);
            case OptionDesc::Type::Float:
                return env::requireFloat(reader.raw(name), option.minValue, option.maxValue, name);
            case OptionDesc::Type::Enum:
            {
                const std::string value = reader.requireEnum(name, option.enumNames);
                int32_t index = 0;
                while (option.enumNames[static_cast<std::size_t>(index)] != value)
                {
                    ++index;
                }
                return index;
            }
            case OptionDesc::Type::Int:
                break;
            }
            if (isSeed(option))
            {
                return static_cast<int32_t>(
                    static_cast<uint32_t>(reader.requireIntInRange(name, 0, std::numeric_limits<uint32_t>::max())));
            }
            return static_cast<int32_t>(reader.requireIntInRange(name, static_cast<int64_t>(option.minValue),
                                                                 static_cast<int64_t>(option.maxValue)));
        }

        // Whether a Reimport of the mesh would rebuild the same pieces.
        bool isRecorded(const fs::path& meshPath, const OptionValues& options)
        {
            const auto metadata =
                asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(meshPath));
            if (!metadata)
            {
                return false;
            }
            for (const auto& [key, value] : options)
            {
                const auto it = metadata->importOptions.find(key);
                if (it == metadata->importOptions.end() || it->second != value)
                {
                    return false;
                }
            }
            return true;
        }

        // The scene's Destructibles that use the pieces but ask for another number of them.
        nlohmann::json outdatedDestructibles(const std::string& fracturedPath, uint32_t pieces)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const services::DestructibleState& destructible : destructiontool::readState(true, false).destructibles)
            {
                if (destructible.fragmentCount != pieces && destructible.fractureAssetRef.isValid() &&
                    asset::isSameAsset(destructible.fractureAssetRef.resolve(), fracturedPath))
                {
                    out.push_back({
                        {"entity", entityId(destructible.entity)},
                        {"name", destructible.name},
                        {"fragmentCount", destructible.fragmentCount}
                    });
                }
            }
            return out;
        }

        // What the mesh itself makes special about its pieces; reads the file's header.
        struct SourceMesh
        {
            std::optional<uint32_t> submeshes;
            bool skinned = false;
        };

        SourceMesh readSourceMesh(const fs::path& meshPath)
        {
            SourceMesh source;
            resource::MeshStreamHandle stream;
            if (stream.openStream(meshPath.string()))
            {
                source.submeshes = stream.getHeader().numSubmeshes;
                source.skinned = stream.hasSkeletonData();
            }
            return source;
        }

        fs::path requireMeshFile(const fs::path& root, const std::string& mesh)
        {
            std::string error;
            const std::optional<fs::path> path = resolveInside(root, mesh, error, ".vfMesh");
            if (!path.has_value())
            {
                throw ArgError("argument 'mesh': " + error);
            }
            std::error_code ec;
            if (!fs::is_regular_file(*path, ec))
            {
                throw ArgError("argument 'mesh': '" + mesh + "' does not exist (assets_list type Mesh lists the "
                               "project's meshes; assets_import makes one from a model file)");
            }
            return *path;
        }

        ToolResult fractureMesh(const ToolContext& context, const std::vector<BoundArg>& boundArgs,
                                const nlohmann::json& args)
        {
            // First: an editor that shuts down cancels the imports it finds.
            const auto cancelToken = controllers::Import::createCancelToken();

            env::rejectUnknownArgs(args, {"mesh", "fragmentCount", "distribution", "seed", "innerUVScale", "convexHulls",
                                          "clusterCount", "clusterRadius"}, "destruction_fracture_mesh");
            const ArgReader reader(args);
            const std::string mesh = reader.requireString("mesh");
            OptionValues options{{"generateFractureData", true}};
            nlohmann::json settings = nlohmann::json::object();
            for (const BoundArg& bound : boundArgs)
            {
                const importConfig::ImportOptionValue value = readArg(reader, bound);
                options[bound.option.key] = value;
                settings[bound.arg.name] = reportedValue(bound.option, value);
            }

            const fs::path root = pathFromUtf8(context.runOnMain([]() -> nlohmann::json
            {
                return pathToUtf8(terrainProjectRoot());
            }).get<std::string>());
            const fs::path meshPath = requireMeshFile(root, mesh);
            std::error_code ec;
            const bool replaced = fs::exists(types::fracturedMeshPathFor(meshPath), ec);

            announceImportStarted(context, {meshPath.string()});
            controllers::ImportResult result;
            std::string importError;
            try
            {
                result = controllers::Import::fractureMesh(meshPath.string(), options, importProgressPublisher(),
                                                           cancelToken);
            }
            catch (const std::exception& e)
            {
                importError = e.what();
                vfLogError("Fracture of {} failed: {}", meshPath.string(), importError);
            }
            const AnnouncedImport announced = announceImportCompleted(context, result);

            std::string fracturedPath;
            std::vector<std::string> warnings;
            for (const controllers::ImportFileResult& file : result.fileResults)
            {
                if (file.cancelled)
                {
                    return ToolResult::error("Cancelled in the editor. Pieces made earlier are unchanged");
                }
                if (file.success)
                {
                    fracturedPath = file.outputPath;
                }
                else
                {
                    importError = file.errorMessage;
                    warnings.push_back(file.errorMessage);
                }
            }
            if (fracturedPath.empty())
            {
                return ToolResult::error("Fracture failed: " + importError + ". Pieces made earlier are unchanged");
            }

            const uint32_t pieces = asset::fracturePieceCount(fracturedPath).value_or(0);
            const SourceMesh source = readSourceMesh(meshPath);
            if (source.submeshes.value_or(1) > 1)
            {
                warnings.push_back("the mesh has " + std::to_string(*source.submeshes) + " submeshes, broken together: "
                                   "every piece draws with the entity's default material");
            }
            if (source.skinned)
            {
                warnings.push_back("the mesh is skinned: it is broken in its bind pose");
            }
            if (settings["distribution"] != "Clustered" && (reader.has("clusterCount") || reader.has("clusterRadius")))
            {
                warnings.push_back("clusterCount and clusterRadius have no effect with distribution Uniform");
            }

            nlohmann::json outdated; // null: the main thread was too busy to look
            if (announced.notified)
            {
                try
                {
                    outdated = context.runOnMain([fracturedPath, pieces]() -> nlohmann::json
                    {
                        return outdatedDestructibles(fracturedPath, pieces);
                    });
                }
                catch (const std::exception& e)
                {
                    warnings.push_back(std::string("the scene's Destructibles could not be checked: ") + e.what());
                }
            }
            else
            {
                warnings.push_back(lateRefreshWarning);
            }

            const std::string fractureAsset = projectRelativeUtf8(root, fs::path(fracturedPath));
            std::string summary = "Broke " + projectRelativeUtf8(root, meshPath) + " into " + std::to_string(pieces) +
                                  " pieces: " + fractureAsset + ".";
            if (outdated.is_array() && !outdated.empty())
            {
                summary += " " + std::to_string(outdated.size()) + " Destructible(s) of the scene still ask for another "
                           "number of pieces: component_set their fragmentCount.";
            }
            const nlohmann::json requestedCount = settings["fragmentCount"];
            const bool recorded = isRecorded(meshPath, options);
            return reply({
                {"mesh", projectRelativeUtf8(root, meshPath)},
                {"fractureAsset", fractureAsset},
                {"fragmentCount", pieces},
                {"requestedCount", requestedCount},
                {"replaced", replaced},
                {"sourceSubmeshes", source.submeshes.has_value() ? nlohmann::json(*source.submeshes)
                                                                 : nlohmann::json(nullptr)},
                {"settings", std::move(settings)},
                {"recordedForReimport", recorded},
                {"outdatedDestructibles", std::move(outdated)},
                {"warnings", std::move(warnings)}
            }, std::move(summary));
        }
    }

    void destructiontool::registerFractureMeshTool(ToolRegistry& registry, const ToolContext& context)
    {
        const std::vector<BoundArg> boundArgs = bindArgs();

        ToolDef tool;
        tool.name = "destruction_fracture_mesh";
        tool.title = "Fracture mesh";
        tool.description =
            "Break a .vfMesh of the project into pieces (Voronoi cells) for the Destructible component. Reads the mesh's "
            "full-detail geometry, all submeshes together, and writes <mesh>_fractured.vfMesh beside it, one submesh per "
            "piece, each with its own convex collider. Running it again replaces that file and keeps every reference to "
            "it. The settings are stored with an imported mesh, so a later Reimport rebuilds the pieces "
            "(recordedForReimport). Then component_add Destructible with fractureAssetRef = the returned fractureAsset. "
            "More pieces cost more: 8-20 suits most props. Can take a minute for a dense mesh; the user can cancel it in "
            "the editor. Not undoable. Returns {mesh, fractureAsset, fragmentCount (the pieces made), requestedCount, "
            "replaced, sourceSubmeshes, settings, recordedForReimport, outdatedDestructibles (entities of the scene that "
            "use these pieces with another fragmentCount), warnings}.";
        nlohmann::json properties{
            {"mesh", schema::string("The .vfMesh to break, relative to the MCP root (as assets_list reports it)")}
        };
        for (const BoundArg& bound : boundArgs)
        {
            properties[bound.arg.name] = argSchema(bound);
        }
        tool.inputSchema = closedObject(std::move(properties), {"mesh"});
        tool.affinity = ThreadAffinity::Worker;
        tool.timeout = std::chrono::milliseconds(300000);
        tool.handler = [context, boundArgs](const nlohmann::json& args) -> ToolResult
        {
            return fractureMesh(context, boundArgs, args);
        };
        registry.add(std::move(tool));
    }
}
