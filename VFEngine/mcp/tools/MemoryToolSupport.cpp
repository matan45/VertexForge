#include "MemoryToolSupport.hpp"

#include "PathSandbox.hpp"

#include "cpumem/CpuMemoryBudget.hpp"
#include "cpumem/CpuMemoryManager.hpp"
#include "events/EventDispatcher.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/resource/ResourceSchedulerEvents.hpp"
#include "launch/ProjectPathRules.hpp"
#include "memory/GpuAllocationStats.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>

namespace mcp::tools::memtool
{
    namespace
    {
        constexpr uint64_t bytesPerMB = 1024ull * 1024ull;
        constexpr float recentReleaseSeconds = 0.25f;

        double round3(double value)
        {
            return std::round(value * 1000.0) / 1000.0;
        }

        std::string lowercase(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        GpuMemory readGpuMemory()
        {
            using Stats = ::memory::GpuAllocationStats;
            constexpr auto relaxed = std::memory_order_relaxed;

            GpuMemory gpu;
            gpu.allocatedBytes = Stats::managedAllocatedBytes.load(relaxed);
            gpu.peakBytes = Stats::managedPeakBytes.load(relaxed);
            gpu.allocations = Stats::managedAllocationCount.load(relaxed);
            gpu.deviceLocal = {
                .usedBytes = Stats::deviceLocalUsedBytes.load(relaxed),
                .capacityBytes = Stats::deviceLocalCapacityBytes.load(relaxed),
                .peakBytes = Stats::deviceLocalPeakUsedBytes.load(relaxed),
                .blocks = Stats::deviceLocalBlockCount.load(relaxed),
                .fragmentationX100 = Stats::deviceLocalFragPercent.load(relaxed)
            };
            gpu.hostVisible = {
                .usedBytes = Stats::hostVisibleUsedBytes.load(relaxed),
                .capacityBytes = Stats::hostVisibleCapacityBytes.load(relaxed),
                .peakBytes = Stats::hostVisiblePeakUsedBytes.load(relaxed),
                .blocks = Stats::hostVisibleBlockCount.load(relaxed),
                .fragmentationX100 = Stats::hostVisibleFragPercent.load(relaxed)
            };
            gpu.dedicatedBytes = Stats::dedicatedAllocatedBytes.load(relaxed);
            gpu.dedicatedDeviceLocalBytes = Stats::dedicatedDeviceLocalBytes.load(relaxed);
            gpu.dedicatedCount = Stats::dedicatedAllocationCount.load(relaxed);
            gpu.ringSizeBytes = Stats::stagingRingSize.load(relaxed);
            gpu.ringUsedBytes = Stats::stagingRingUsed.load(relaxed);
            gpu.ringPendingTransfers = Stats::stagingPendingTransfers.load(relaxed);
            gpu.ringOverflows = Stats::stagingOverflowCount.load(relaxed);
            gpu.vramBudgetBytes = Stats::vramBudgetBytes.load(relaxed);
            gpu.vramUsageBytes = Stats::vramUsageBytes.load(relaxed);
            return gpu;
        }

        // nullopt when no service answers it.
        template <typename Query>
        auto queryIfServed(const Query& query) -> std::optional<decltype(events::EventDispatcher::instance().query(query))>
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

        nlohmann::json poolJson(const GpuPool& pool)
        {
            return {
                {"usedMB", toMB(pool.usedBytes)},
                {"capacityMB", toMB(pool.capacityBytes)},
                {"peakMB", toMB(pool.peakBytes)},
                {"blocks", pool.blocks},
                {"fragmentationPercent", round3(pool.fragmentationX100 / 100.0)}
            };
        }

        nlohmann::json gpuJson(const GpuMemory& gpu)
        {
            nlohmann::json vram;
            if (gpu.vramBudgetBytes > 0)
            {
                vram = {{"budgetMB", toMB(gpu.vramBudgetBytes)}, {"usageMB", toMB(gpu.vramUsageBytes)}};
            }
            return {
                {"allocatedMB", toMB(gpu.allocatedBytes)},
                {"peakMB", toMB(gpu.peakBytes)},
                {"allocations", gpu.allocations},
                {"deviceLocal", poolJson(gpu.deviceLocal)},
                {"hostVisible", poolJson(gpu.hostVisible)},
                {"dedicated", {
                    {"MB", toMB(gpu.dedicatedBytes)},
                    {"deviceLocalMB", toMB(gpu.dedicatedDeviceLocalBytes)},
                    {"count", gpu.dedicatedCount}
                }},
                {"stagingRing", {
                    {"sizeMB", toMB(gpu.ringSizeBytes)},
                    {"usedMB", toMB(gpu.ringUsedBytes)},
                    {"pendingTransfers", gpu.ringPendingTransfers},
                    {"overflows", gpu.ringOverflows}
                }},
                {"vram", std::move(vram)}
            };
        }

        nlohmann::json categoriesJson(std::vector<::memory::CategoryView> categories)
        {
            std::sort(categories.begin(), categories.end(), [](const auto& a, const auto& b)
            {
                return a.bytes != b.bytes ? a.bytes > b.bytes : a.name < b.name;
            });
            nlohmann::json list = nlohmann::json::array();
            for (const ::memory::CategoryView& category : categories)
            {
                list.push_back({{"name", category.name},
                                {"kind", ::memory::categoryKindName(category.kind)},
                                {"MB", toMB(category.bytes)},
                                {"peakMB", toMB(category.peak)}});
            }
            return list;
        }

        std::string mbText(uint64_t bytes)
        {
            return budgetMbJson(bytes).dump() + " MB";
        }

        nlohmann::json warningsJson(const MemorySample& sample, uint64_t usedBytes)
        {
            nlohmann::json warnings = nlohmann::json::array();
            const uint64_t budget = sample.cpu.budgetBytes;
            const uint64_t assetBudget = sample.assets.totalBudgetBytes;
            if (budget > 0 && usedBytes > budget)
            {
                warnings.push_back("Over the CPU budget: " + mbText(usedBytes) + " in use, budget " + mbText(budget) +
                                   ". New loads wait for free memory.");
            }
            if (sample.assets.overBudget)
            {
                warnings.push_back("Over the asset budget: " + mbText(sample.assets.trackedBytes) +
                                   " of assets loaded, budget " + mbText(assetBudget) +
                                   ". Unreferenced assets are released at once.");
            }
            if (sample.cpu.gateState != ::memory::GateState::Open)
            {
                warnings.push_back("The load gate is " + std::string(::memory::gateStateName(sample.cpu.gateState)) +
                                   "; loads waiting for memory: " + std::to_string(sample.cpu.deferredLoadCount) + ".");
            }
            if (budget != assetBudget)
            {
                warnings.push_back("The asset budget (" + mbText(assetBudget) + ") differs from the CPU budget (" +
                                   mbText(budget) + "): something changed one of them alone. memory_set_budget sets both.");
            }
            return warnings;
        }

        const char* stateName(::resource::AssetState state)
        {
            switch (state)
            {
            case ::resource::AssetState::Active: return "active";
            case ::resource::AssetState::PendingRelease: return "pendingRelease";
            case ::resource::AssetState::Released: return "released";
            }
            return "unknown";
        }

        // The entry with its reported path, empty when the asset database does not know it.
        struct Row
        {
            const ::resource::AssetEntry* entry = nullptr;
            std::string path;
        };

        bool byPathThenGuid(const Row& a, const Row& b)
        {
            if (a.path.empty() != b.path.empty())
            {
                return b.path.empty();  // unknown paths last
            }
            return a.path != b.path ? a.path < b.path : a.entry->guid < b.entry->guid;
        }

        bool comesBefore(const Row& a, const Row& b, SortBy sortBy)
        {
            if (sortBy == SortBy::Memory && a.entry->estimatedMemoryBytes != b.entry->estimatedMemoryBytes)
            {
                return a.entry->estimatedMemoryBytes > b.entry->estimatedMemoryBytes;
            }
            if (sortBy == SortBy::Refs && a.entry->refCount != b.entry->refCount)
            {
                return a.entry->refCount > b.entry->refCount;
            }
            return byPathThenGuid(a, b);
        }

        nlohmann::json byTypeJson(const std::vector<::resource::AssetEntry>& entries)
        {
            struct TypeTotals
            {
                const char* name = "";
                std::size_t count = 0;
                uint64_t bytes = 0;
            };
            std::map<::resource::AssetType, TypeTotals> totals;
            for (const ::resource::AssetEntry& entry : entries)
            {
                TypeTotals& type = totals[entry.type];
                type.name = ::resource::assetTypeName(entry.type);
                ++type.count;
                type.bytes += entry.estimatedMemoryBytes;
            }

            std::vector<TypeTotals> sorted;
            sorted.reserve(totals.size());
            for (const auto& [type, total] : totals)
            {
                sorted.push_back(total);
            }
            std::stable_sort(sorted.begin(), sorted.end(),
                             [](const TypeTotals& a, const TypeTotals& b) { return a.bytes > b.bytes; });

            nlohmann::json list = nlohmann::json::array();
            for (const TypeTotals& type : sorted)
            {
                list.push_back({{"type", type.name}, {"count", type.count}, {"MB", toMB(type.bytes)}});
            }
            return list;
        }
    }

    MemorySample collectMemory()
    {
        MemorySample sample;
        sample.process = ::memory::queryProcessMemory();
        sample.cpu = ::memory::CpuMemoryManager::instance().snapshot();
        sample.assets = events::EventDispatcher::instance().query(events::lifecycle::QueryMemoryBudgetQuery{});
        sample.gpu = readGpuMemory();
        sample.loads = queryIfServed(events::resource::GetResourceSchedulerStatsQuery{});
        sample.undo = queryIfServed(events::undoredo::GetUndoHistoryStatsQuery{});
        return sample;
    }

    nlohmann::json memoryJson(const MemorySample& sample)
    {
        const uint64_t decoded = sample.assets.trackedBytes;
        const uint64_t used = decoded + sample.cpu.totalReservedBytes;
        const uint64_t budget = sample.cpu.budgetBytes;
        // As in the Memory Diagnostics window: reservations are estimates of loads to come, not RAM in use.
        const uint64_t tracked = decoded + sample.cpu.totalTrackedBytes;
        const uint64_t workingSet = sample.process.workingSetBytes;

        nlohmann::json loads;
        if (sample.loads)
        {
            loads = {{"pending", sample.loads->pendingCount},
                     {"inFlight", sample.loads->inFlightCount},
                     {"completedLastFrame", sample.loads->completedThisFrame},
                     {"cancelledLastFrame", sample.loads->cancelledThisFrame}};
        }
        nlohmann::json undo;
        if (sample.undo)
        {
            undo = {{"undoSteps", sample.undo->undoCount},
                    {"redoSteps", sample.undo->redoCount},
                    {"MB", toMB(sample.undo->totalBytes)},
                    {"maxSteps", sample.undo->maxDepth},
                    {"maxMB", toMB(sample.undo->maxBytes)}};
        }

        return {
            {"process", {
                {"workingSetMB", toMB(workingSet)},
                {"trackedMB", toMB(tracked)},
                {"untrackedMB", toMB(workingSet > tracked ? workingSet - tracked : 0)},
                {"systemTotalMB", toMB(sample.process.systemTotalBytes)},
                {"systemAvailableMB", toMB(sample.process.systemAvailBytes)}
            }},
            {"cpu", {
                {"budgetMB", budgetMbJson(budget)},
                {"usedMB", toMB(used)},
                {"headroomMB", budget == 0 ? nlohmann::json(nullptr)
                                           : nlohmann::json(toMB(budget > used ? budget - used : 0))},
                {"decodedAssetsMB", toMB(decoded)},
                {"reservedMB", toMB(sample.cpu.totalReservedBytes)},
                {"transientMB", toMB(sample.cpu.totalTrackedBytes)},
                {"gate", ::memory::gateStateName(sample.cpu.gateState)},
                {"deferredLoads", sample.cpu.deferredLoadCount},
                {"categories", categoriesJson(sample.cpu.categories)}
            }},
            {"assets", {
                {"budgetMB", budgetMbJson(sample.assets.totalBudgetBytes)},
                {"trackedMB", toMB(decoded)},
                {"overBudget", sample.assets.overBudget}
            }},
            {"gpu", gpuJson(sample.gpu)},
            {"loads", std::move(loads)},
            {"undo", std::move(undo)},
            {"warnings", warningsJson(sample, used)}
        };
    }

    double toMB(uint64_t bytes)
    {
        return round3(static_cast<double>(bytes) / static_cast<double>(bytesPerMB));
    }

    nlohmann::json budgetMbJson(uint64_t bytes)
    {
        return bytes % bytesPerMB == 0 ? nlohmann::json(bytes / bytesPerMB) : nlohmann::json(toMB(bytes));
    }

    std::optional<std::string> budgetProblem(int64_t budgetMB, uint64_t usedBytes)
    {
        if (::memory::budgetHolds(static_cast<uint64_t>(budgetMB) * bytesPerMB, usedBytes))
        {
            return std::nullopt;
        }
        const std::string needed = std::to_string(::memory::smallestBudgetMB(usedBytes));
        return "budgetMB " + std::to_string(budgetMB) + " is below the " + needed +
               " MB in use: loads would wait for memory that is never freed and run only one at a time. Use at least " +
               needed + ", or 0 for no budget";
    }

    std::string relativeToRoot(const std::optional<std::filesystem::path>& root, const std::filesystem::path& path)
    {
        if (root)
        {
            if (const auto relative = launch::lexicallyRelativeInside(*root, path))
            {
                return genericPathToUtf8(*relative);
            }
        }
        return genericPathToUtf8(path.lexically_normal());
    }

    nlohmann::json lifecycleJson(const std::vector<::resource::AssetEntry>& entries, const AssetPaths& paths,
                                 const LifecycleFilter& filter)
    {
        const std::string needle = lowercase(filter.contains);
        uint64_t totalBytes = 0;
        std::size_t pendingRelease = 0;
        std::vector<Row> matches;
        for (const ::resource::AssetEntry& entry : entries)
        {
            totalBytes += entry.estimatedMemoryBytes;
            pendingRelease += entry.state == ::resource::AssetState::PendingRelease ? 1 : 0;

            const auto known = paths.find(entry.guid);
            Row row{&entry, known != paths.end() ? known->second : std::string()};
            if ((filter.type && entry.type != *filter.type) || (filter.state && entry.state != *filter.state) ||
                (!needle.empty() && lowercase(row.path).find(needle) == std::string::npos))
            {
                continue;
            }
            matches.push_back(std::move(row));
        }
        std::sort(matches.begin(), matches.end(),
                  [&filter](const Row& a, const Row& b) { return comesBefore(a, b, filter.sortBy); });

        nlohmann::json list = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min(matches.size(), filter.max); ++i)
        {
            const ::resource::AssetEntry& entry = *matches[i].entry;
            nlohmann::json item{
                {"path", matches[i].path.empty() ? nlohmann::json(nullptr) : nlohmann::json(matches[i].path)},
                {"guid", entry.guid.toString()},
                {"type", ::resource::assetTypeName(entry.type)},
                {"refs", entry.refCount},
                {"MB", toMB(entry.estimatedMemoryBytes)},
                {"state", stateName(entry.state)}
            };
            if (entry.state == ::resource::AssetState::PendingRelease)
            {
                item["graceSeconds"] = round3(std::max(0.0f, entry.graceTimeRemaining));
            }
            list.push_back(std::move(item));
        }

        return {
            {"totals", {{"assets", entries.size()}, {"pendingRelease", pendingRelease}, {"MB", toMB(totalBytes)}}},
            {"byType", byTypeJson(entries)},
            {"assets", std::move(list)},
            {"matched", matches.size()},
            {"truncated", matches.size() > filter.max}
        };
    }

    ReleaseSelection selectReleasable(const std::vector<::resource::AssetEntry>& pending, float graceSeconds,
                                      std::size_t limit)
    {
        ReleaseSelection selection;
        for (const ::resource::AssetEntry& entry : pending)
        {
            if (entry.state != ::resource::AssetState::PendingRelease || entry.refCount > 0)
            {
                continue;
            }
            if (graceSeconds - entry.graceTimeRemaining < recentReleaseSeconds)
            {
                selection.tooRecent.push_back(entry);
            }
            else if (selection.release.size() < limit)
            {
                selection.release.push_back(entry);
            }
        }
        return selection;
    }
}
