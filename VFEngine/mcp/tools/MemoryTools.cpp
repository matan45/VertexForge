#include "CoreTools.hpp"
#include "EnvironmentToolSupport.hpp"
#include "MemoryToolSupport.hpp"
#include "PathSandbox.hpp"
#include "SettingsTable.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"
#include "../protocol/ArgReader.hpp"

#include "asset/AssetGUID.hpp"
#include "cpumem/CpuMemoryBudget.hpp"
#include "events/EventDispatcher.hpp"
#include "events/asset/AssetDatabaseEvents.hpp"
#include "events/editor/EditorSettingsEvents.hpp"
#include "events/lifecycle/AssetLifecycleEvents.hpp"
#include "events/memory/CpuMemoryEvents.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetTypes.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// VK-1817: memory_get, assets_lifecycle_get, memory_set_budget and assets_force_release. All run on the main thread.
namespace mcp::tools
{
    namespace
    {
        using ::resource::AssetEntry;
        using ::resource::AssetState;
        using ::resource::AssetType;

        constexpr int64_t maxBudgetMB = ::memory::maxBudgetMB;
        constexpr int64_t maxListed = 2000;
        constexpr int64_t defaultListed = 100;
        constexpr std::size_t maxReleases = 64;
        constexpr uint64_t bytesPerMB = 1024ull * 1024ull;
        constexpr std::chrono::milliseconds releaseTimeout{30000};

        events::EventDispatcher& dispatcher()
        {
            return events::EventDispatcher::instance();
        }

        // ------------------------------------------------------------------
        // memory_get, memory_set_budget
        // ------------------------------------------------------------------

        void registerMemoryGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "memory_get";
            tool.title = "Get memory use";
            tool.description =
                "Memory use of the editor: the process, the CPU memory budget and its load gate, tracked assets, GPU "
                "allocations, the load queue and the undo history, as the Memory Diagnostics window shows them. All sizes "
                "are MB (1024*1024 bytes). cpu.usedMB = decoded assets + reservations of loads in progress; over budget the "
                "gate closes and loads wait. cpu.transientMB = import scratch and upload staging, outside the budget. "
                "gpu.allocatedMB = deviceLocal.usedMB + hostVisible.usedMB + dedicated.MB; dedicated.deviceLocalMB is the part of "
                "dedicated in VRAM. gpu.vram = the driver's own numbers for this process, null in the first second and not "
                "renewed while nothing is drawn. assets are listed by assets_lifecycle_get.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "memory_get");
                nlohmann::json memory = memtool::memoryJson(memtool::collectMemory());
                std::string summary = std::format("Process {:.0f} MB, assets {:.0f} MB, GPU {:.0f} MB",
                                                  memory["process"]["workingSetMB"].get<double>(),
                                                  memory["assets"]["trackedMB"].get<double>(),
                                                  memory["gpu"]["allocatedMB"].get<double>());
                summary += memory["warnings"].empty() ? "." : "; see warnings.";
                return reply(std::move(memory), std::move(summary));
            };
            registry.add(std::move(tool));
        }

        struct Budgets
        {
            uint64_t cpuBytes = 0;
            uint64_t assetBytes = 0;
            uint64_t usedBytes = 0;  // decoded + reserved, what the load gate compares with the budget

            bool bothAre(uint64_t bytes) const { return cpuBytes == bytes && assetBytes == bytes; }
        };

        Budgets readBudgets()
        {
            const events::memory::CpuMemoryStatus cpu = dispatcher().query(events::memory::QueryCpuMemoryStatusQuery{});
            const events::lifecycle::MemoryBudgetStatus assets =
                dispatcher().query(events::lifecycle::QueryMemoryBudgetQuery{});
            return {.cpuBytes = cpu.budgetBytes,
                    .assetBytes = assets.totalBudgetBytes,
                    .usedBytes = assets.trackedBytes + cpu.reservedBytes};
        }

        // Whether the editor preferences hold this budget (the command does not report a failed save).
        bool isSaved(uint64_t bytes)
        {
            try
            {
                return dispatcher().query(events::editor::GetEditorSettingsQuery{}).memory.cpuMemoryBudgetBytes == bytes;
            }
            catch (const std::runtime_error&)
            {
                return false;
            }
        }

        void registerMemorySetBudget(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "memory_set_budget";
            tool.title = "Set the CPU memory budget";
            tool.description =
                "Set the CPU memory budget in MB (0 = no budget; default 8192). Over budget, unreferenced assets are "
                "released at once and new loads wait. Sets the Memory Diagnostics budget and the asset budget together. "
                "SAVED in the editor preferences for every project: set previousBudgetMB back when done. A budget below the "
                "memory in use is refused, because loads would then stall. Not undoable; refused while a scene load is "
                "pending.";
            tool.inputSchema = closedObject(
                {{"budgetMB", schema::integerRange("The budget in MB (0-65536). 0 = no budget.", 0, maxBudgetMB)}},
                {"budgetMB"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"budgetMB"}, "memory_set_budget");
                const int64_t budgetMB = ArgReader(args).requireIntInRange("budgetMB", 0, maxBudgetMB);
                if (const auto blocker = env::sceneLoadBlocker("change the memory budget"))
                {
                    return ToolResult::error(*blocker);
                }

                const uint64_t requested = static_cast<uint64_t>(budgetMB) * bytesPerMB;
                const Budgets before = readBudgets();
                const bool changed = !before.bothAre(requested);
                Budgets after = before;
                if (changed)
                {
                    if (const auto problem = memtool::budgetProblem(budgetMB, before.usedBytes))
                    {
                        return ToolResult::error(*problem);
                    }
                    events::memory::SetCpuMemoryBudgetCommand command;
                    command.budgetBytes = requested;
                    dispatcher().execute(command);
                    after = readBudgets();
                    if (!after.bothAre(requested))
                    {
                        return ToolResult::error("the engine did not take the budget over; check memory_get");
                    }
                }

                const std::string value = budgetMB == 0 ? "off" : std::to_string(budgetMB) + " MB";
                return reply({{"budgetMB", budgetMB},
                              {"previousBudgetMB", memtool::budgetMbJson(before.cpuBytes)},
                              {"usedMB", memtool::toMB(after.usedBytes)},
                              {"changed", changed},
                              {"saved", isSaved(requested)}},
                             (changed ? "The memory budget is now " : "The memory budget already is ") + value + ".");
            };
            registry.add(std::move(tool));
        }

        // ------------------------------------------------------------------
        // assets_lifecycle_get, assets_force_release
        // ------------------------------------------------------------------

        // The path the asset database holds. Never AssetRef::resolve(): for an unknown GUID it scans every .vfmeta.
        std::optional<std::string> databasePath(const asset::AssetGUID& guid)
        {
            events::assetdb::GetAssetPathQuery query;
            query.guid = guid;
            return dispatcher().query(query);
        }

        nlohmann::json pathJson(const std::optional<std::filesystem::path>& root, const std::optional<std::string>& path)
        {
            // Engine paths are narrow strings.
            return path ? nlohmann::json(memtool::relativeToRoot(root, std::filesystem::path(*path)))
                        : nlohmann::json(nullptr);
        }

        std::vector<std::string> assetTypeNames()
        {
            std::vector<std::string> names;
            for (uint8_t i = 0; i < static_cast<uint8_t>(AssetType::COUNT); ++i)
            {
                // WorldSector only tags load requests, it is never a tracked asset.
                if (static_cast<AssetType>(i) != AssetType::WorldSector)
                {
                    names.emplace_back(::resource::assetTypeName(static_cast<AssetType>(i)));
                }
            }
            return names;
        }

        std::optional<AssetType> assetTypeByName(const std::string& name)
        {
            for (uint8_t i = 0; i < static_cast<uint8_t>(AssetType::COUNT); ++i)
            {
                if (name == ::resource::assetTypeName(static_cast<AssetType>(i)))
                {
                    return static_cast<AssetType>(i);
                }
            }
            return std::nullopt;
        }

        memtool::LifecycleFilter parseFilter(const ArgReader& reader)
        {
            memtool::LifecycleFilter filter;
            if (reader.has("type"))
            {
                filter.type = assetTypeByName(reader.requireEnum("type", assetTypeNames()));
            }
            const std::string state = reader.optEnum("state", {"all", "active", "pendingRelease"}, "all");
            if (state != "all")
            {
                filter.state = state == "active" ? AssetState::Active : AssetState::PendingRelease;
            }
            const std::string sortBy = reader.optEnum("sortBy", {"memory", "refs", "path"}, "memory");
            filter.sortBy = sortBy == "refs" ? memtool::SortBy::Refs
                : sortBy == "path" ? memtool::SortBy::Path : memtool::SortBy::Memory;
            filter.contains = reader.optString("contains");
            filter.max = static_cast<std::size_t>(reader.optIntInRange("max", 1, maxListed, defaultListed));
            return filter;
        }

        void registerAssetsLifecycleGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "assets_lifecycle_get";
            tool.title = "List loaded assets";
            tool.description =
                "Loaded assets with their reference counts and decoded size in RAM (the Asset Lifecycle window). refs = "
                "entities, materials and loader caches that hold the asset. An asset nobody references waits graceSeconds "
                "and is then released by the engine. MB is the decoded CPU size, 0 when the engine does not know it; GPU "
                "memory is in memory_get. totals and byType cover every loaded asset, matched counts the filtered ones. "
                "Paths are relative to the MCP root; null when the asset database does not know the asset.";
            tool.inputSchema = closedObject({
                {"type", schema::enumString("Only this asset type. Omit for all.", assetTypeNames())},
                {"state", schema::enumString("Default all.", {"all", "active", "pendingRelease"})},
                {"contains", schema::string("Case-insensitive substring filter on the path")},
                {"sortBy", schema::enumString("Default memory (largest first); refs = most referenced first.",
                                              {"memory", "refs", "path"})},
                {"max", schema::integerRange("Maximum entries (1-2000). Default 100.", 1, maxListed)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"type", "state", "contains", "sortBy", "max"}, "assets_lifecycle_get");
                const memtool::LifecycleFilter filter = parseFilter(ArgReader(args));

                const std::vector<AssetEntry> entries = dispatcher().query(events::lifecycle::QueryAssetStatsQuery{});
                const auto root = tryTerrainProjectRoot();
                memtool::AssetPaths paths;
                paths.reserve(entries.size());
                for (const AssetEntry& entry : entries)
                {
                    if (const auto path = databasePath(entry.guid))
                    {
                        paths.emplace(entry.guid, memtool::relativeToRoot(root, std::filesystem::path(*path)));
                    }
                }

                nlohmann::json assets = memtool::lifecycleJson(entries, paths, filter);
                std::string summary = std::format("{} assets loaded ({:.1f} MB), {} waiting for release; {} match.",
                                                  entries.size(), assets["totals"]["MB"].get<double>(),
                                                  assets["totals"]["pendingRelease"].get<std::size_t>(),
                                                  assets["matched"].get<std::size_t>());
                return reply(std::move(assets), std::move(summary));
            };
            registry.add(std::move(tool));
        }

        // The loaded asset the agent named: a guid of assets_lifecycle_get, or a path relative to `root` or absolute.
        std::optional<AssetEntry> findLoaded(const std::vector<AssetEntry>& entries, const std::string& name,
                                             const std::optional<std::filesystem::path>& root)
        {
            if (asset::AssetGUID::isStrictHex16(name))
            {
                const asset::AssetGUID guid = asset::AssetGUID::fromString(name);
                const auto found = std::find_if(entries.begin(), entries.end(),
                                                [&guid](const AssetEntry& entry) { return entry.guid == guid; });
                return found != entries.end() ? std::optional(*found) : std::nullopt;
            }

            const std::filesystem::path wanted = pathFromUtf8(memtool::relativeToRoot(root, pathFromUtf8(name)));
            for (const AssetEntry& entry : entries)
            {
                const auto path = databasePath(entry.guid);
                if (path && detail::componentEquals(
                        pathFromUtf8(memtool::relativeToRoot(root, std::filesystem::path(*path))), wanted))
                {
                    return entry;
                }
            }
            return std::nullopt;
        }

        // Releases the chosen assets and reports what became of each.
        nlohmann::json releaseNow(const std::vector<AssetEntry>& pending,
                                  const std::optional<std::filesystem::path>& root)
        {
            const memtool::ReleaseSelection selection = memtool::selectReleasable(
                pending, ::resource::AssetLifecycleManager::instance().getGracePeriodSeconds(), maxReleases);

            nlohmann::json skipped = nlohmann::json::array();
            const auto skip = [&skipped](const AssetEntry& entry, nlohmann::json path, const char* reason)
            {
                skipped.push_back({{"path", std::move(path)}, {"guid", entry.guid.toString()}, {"reason", reason}});
            };
            for (const AssetEntry& entry : selection.tooRecent)
            {
                skip(entry, pathJson(root, databasePath(entry.guid)),
                     "released a moment ago, a frame may still draw it");
            }

            std::vector<std::pair<AssetEntry, nlohmann::json>> requested;
            for (const AssetEntry& entry : selection.release)
            {
                const std::optional<std::string> path = databasePath(entry.guid);
                if (!path)
                {
                    skip(entry, nullptr, "no path in the asset database");
                    continue;
                }
                events::lifecycle::ForceReleaseAssetCommand command;
                command.path = *path;
                dispatcher().execute(command);
                requested.emplace_back(entry, pathJson(root, path));
            }

            // The command has no result: what is still tracked was not released.
            const std::vector<AssetEntry> left = dispatcher().query(events::lifecycle::QueryAssetStatsQuery{});
            nlohmann::json released = nlohmann::json::array();
            uint64_t releasedBytes = 0;
            for (auto& [entry, path] : requested)
            {
                const auto still = std::find_if(left.begin(), left.end(),
                                                [&guid = entry.guid](const AssetEntry& other) { return other.guid == guid; });
                if (still != left.end())
                {
                    skip(entry, std::move(path),
                         still->refCount > 0 ? "referenced again" : "the engine did not release it");
                    continue;
                }
                releasedBytes += entry.estimatedMemoryBytes;
                released.push_back({{"path", std::move(path)},
                                    {"type", ::resource::assetTypeName(entry.type)},
                                    {"MB", memtool::toMB(entry.estimatedMemoryBytes)}});
            }

            uint64_t trackedBytes = 0;
            for (const AssetEntry& entry : left)
            {
                trackedBytes += entry.estimatedMemoryBytes;
            }
            const auto stillPending = std::count_if(left.begin(), left.end(), [](const AssetEntry& entry)
            {
                return entry.state == AssetState::PendingRelease;
            });
            return {{"released", std::move(released)},
                    {"releasedMB", memtool::toMB(releasedBytes)},
                    {"skipped", std::move(skipped)},
                    {"pendingRelease", stillPending},
                    {"trackedMB", memtool::toMB(trackedBytes)}};
        }

        void registerAssetsForceRelease(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "assets_force_release";
            tool.title = "Release unreferenced assets";
            tool.description =
                "Release unreferenced assets now instead of after their grace period (at most 5 s). allPending:true releases "
                "everything assets_lifecycle_get lists as pendingRelease, at most 64 per call; path releases one. An asset "
                "that is still referenced is refused: delete or change what uses it first. A released asset is loaded from "
                "disk again when something needs it. Not undoable; refused while a scene load is pending.";
            tool.inputSchema = closedObject({
                {"path", schema::string("One asset: its path relative to the MCP root, or its guid from "
                                        "assets_lifecycle_get. Pass either path or allPending.")},
                {"allPending", schema::boolean("true = every asset that waits for its release")}
            });
            tool.timeout = releaseTimeout;
            tool.destructive = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"path", "allPending"}, "assets_force_release");
                const ArgReader reader(args);
                const bool one = reader.has("path");
                if (one == reader.has("allPending"))
                {
                    throw ArgError("pass either 'path' or 'allPending':true");
                }
                const std::string name = reader.optString("path");
                if (one && name.empty())
                {
                    throw ArgError("argument 'path' must not be empty");
                }
                if (!one && !reader.requireBool("allPending"))
                {
                    throw ArgError("argument 'allPending' must be true; to release one asset pass 'path'");
                }
                if (const auto blocker = env::sceneLoadBlocker("release assets"))
                {
                    return ToolResult::error(*blocker);
                }

                const auto root = tryTerrainProjectRoot();
                std::vector<AssetEntry> pending;
                std::string note;
                if (one)
                {
                    const auto entry =
                        findLoaded(dispatcher().query(events::lifecycle::QueryAssetStatsQuery{}), name, root);
                    if (!entry)
                    {
                        note = "'" + name + "' is not loaded";
                    }
                    else if (entry->refCount > 0)
                    {
                        return ToolResult::error("'" + name + "' is in use (" + std::to_string(entry->refCount) +
                                                 (entry->refCount == 1 ? " reference" : " references") +
                                                 "); only unreferenced assets can be released");
                    }
                    else
                    {
                        pending.push_back(*entry);
                    }
                }
                else
                {
                    pending = dispatcher().query(events::lifecycle::QueryPendingReleasesQuery{});
                }

                nlohmann::json result = releaseNow(pending, root);
                std::string summary = std::format("Released {} assets ({:.1f} MB), skipped {}; {} still wait.",
                                                  result["released"].size(), result["releasedMB"].get<double>(),
                                                  result["skipped"].size(), result["pendingRelease"].get<int64_t>());
                if (!note.empty())
                {
                    result["note"] = note;
                    summary = note + ".";
                }
                return reply(std::move(result), std::move(summary));
            };
            registry.add(std::move(tool));
        }
    }

    void registerMemoryTools(ToolRegistry& registry, const ToolContext&)
    {
        registerMemoryGet(registry);
        registerAssetsLifecycleGet(registry);
        registerMemorySetBudget(registry);
        registerAssetsForceRelease(registry);
    }
}
