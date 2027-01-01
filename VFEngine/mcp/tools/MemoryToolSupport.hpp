#pragma once

#include "asset/AssetGUID.hpp"
#include "cpumem/CpuMemorySnapshot.hpp"
#include "data/UndoTypes.hpp"
#include "events/lifecycle/AssetLifecycleEvents.hpp"
#include "resource/AssetTypes.hpp"
#include "resource/ResourceLoadTypes.hpp"
#include "stats/ProcessMemoryProbe.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// VK-1817: the reading and the JSON of the memory tools (MemoryTools.cpp). The functions that dispatch say "Main
// thread"; the others are pure.
namespace mcp::tools::memtool
{
    // Plain copies of memory::GpuAllocationStats' counters.
    struct GpuPool
    {
        uint64_t usedBytes = 0;
        uint64_t capacityBytes = 0;
        uint64_t peakBytes = 0;
        uint32_t blocks = 0;
        uint32_t fragmentationX100 = 0;
    };

    struct GpuMemory
    {
        uint64_t allocatedBytes = 0;
        uint64_t peakBytes = 0;
        uint64_t allocations = 0;
        GpuPool deviceLocal;
        GpuPool hostVisible;
        uint64_t dedicatedBytes = 0;
        uint64_t dedicatedDeviceLocalBytes = 0;
        uint32_t dedicatedCount = 0;
        uint64_t ringSizeBytes = 0;
        uint64_t ringUsedBytes = 0;
        uint32_t ringPendingTransfers = 0;
        uint32_t ringOverflows = 0;
        // The driver's numbers for this process. 0 until the renderer's first query, 64 frames after the start.
        uint64_t vramBudgetBytes = 0;
        uint64_t vramUsageBytes = 0;
    };

    struct MemorySample
    {
        ::memory::ProcessMemoryInfo process;
        ::memory::CpuMemorySnapshotData cpu;
        events::lifecycle::MemoryBudgetStatus assets;
        GpuMemory gpu;
        std::optional<::resource::SchedulerStats> loads;
        std::optional<services::UndoHistoryStats> undo;
    };

    // Main thread.
    MemorySample collectMemory();

    nlohmann::json memoryJson(const MemorySample& sample);

    // MB (1024 * 1024 bytes) with 3 decimals.
    double toMB(uint64_t bytes);
    // A whole number of MB as an integer, otherwise like toMB.
    nlohmann::json budgetMbJson(uint64_t bytes);

    // Why a budget cannot be set while `usedBytes` are decoded or reserved; nullopt when it can.
    std::optional<std::string> budgetProblem(int64_t budgetMB, uint64_t usedBytes);

    // `path` relative to `root` with '/' separators, or the whole path when it lies outside or there is no root.
    // Only compares the text (ignoring case): no disk access per asset.
    std::string relativeToRoot(const std::optional<std::filesystem::path>& root, const std::filesystem::path& path);

    using AssetPaths = std::unordered_map<asset::AssetGUID, std::string, asset::AssetGUID::Hash>;

    enum class SortBy
    {
        Memory,
        Refs,
        Path
    };

    struct LifecycleFilter
    {
        std::optional<::resource::AssetType> type;
        std::optional<::resource::AssetState> state;
        std::string contains;  // case-insensitive, on the reported path; an asset without a path never matches
        SortBy sortBy = SortBy::Memory;
        std::size_t max = 100;
    };

    // `paths` holds the reported path of each asset the asset database knows.
    nlohmann::json lifecycleJson(const std::vector<::resource::AssetEntry>& entries, const AssetPaths& paths,
                                 const LifecycleFilter& filter);

    struct ReleaseSelection
    {
        std::vector<::resource::AssetEntry> release;
        std::vector<::resource::AssetEntry> tooRecent;
    };

    // At most `limit` unreferenced assets, oldest first. One that lost its last reference a moment ago is left
    // alone: a frame the GPU still draws may use it.
    ReleaseSelection selectReleasable(const std::vector<::resource::AssetEntry>& pending, float graceSeconds,
                                      std::size_t limit);
}
