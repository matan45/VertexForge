#pragma once

#include <atomic>
#include <cstdint>

namespace memory {

	// Runtime allocation counters. VulkanMemoryManager writes them; the staging fields come from
	// StagingRingBuffer and TransferManager.
	struct GpuAllocationStats {
		// Everything the manager holds: the used parts of its blocks and the dedicated allocations.
		// It derives them (VK-1984): counted beside it, they missed every direct free().
		static inline std::atomic<uint64_t> managedAllocationCount{0};
		static inline std::atomic<uint64_t> managedAllocatedBytes{0};

		// Per-type block stats (updated by VulkanMemoryManager)
		static inline std::atomic<uint32_t> deviceLocalBlockCount{0};
		static inline std::atomic<uint64_t> deviceLocalUsedBytes{0};
		static inline std::atomic<uint64_t> deviceLocalCapacityBytes{0};
		static inline std::atomic<uint32_t> deviceLocalFragPercent{0}; // x100 for precision

		static inline std::atomic<uint32_t> hostVisibleBlockCount{0};
		static inline std::atomic<uint64_t> hostVisibleUsedBytes{0};
		static inline std::atomic<uint64_t> hostVisibleCapacityBytes{0};
		static inline std::atomic<uint32_t> hostVisibleFragPercent{0};

		// Dedicated allocations (oversized)
		static inline std::atomic<uint32_t> dedicatedAllocationCount{0};
		static inline std::atomic<uint64_t> dedicatedAllocatedBytes{0};
		// The part of them that is not host-visible. The rest are staging buffers in system RAM.
		static inline std::atomic<uint64_t> dedicatedDeviceLocalBytes{0};

		// Block reclamation
		static inline std::atomic<uint64_t> blocksReclaimed{0};

		// Peak watermarks (high-water marks since the last reset; reset from UI)
		static inline std::atomic<uint64_t> deviceLocalPeakUsedBytes{0};
		static inline std::atomic<uint64_t> hostVisiblePeakUsedBytes{0};
		static inline std::atomic<uint64_t> managedPeakBytes{0};

		// Real driver VRAM budget/usage for the device-local heap(s).
		// From VK_EXT_memory_budget when available, else the device-local heap
		// size with our own tracked usage as a fallback.
		static inline std::atomic<uint64_t> vramBudgetBytes{0};
		static inline std::atomic<uint64_t> vramUsageBytes{0};

		// Resets the peak watermarks to the supplied current values.
		static void resetPeaks(uint64_t deviceLocalUsed, uint64_t hostVisibleUsed, uint64_t managed) {
			deviceLocalPeakUsedBytes.store(deviceLocalUsed, std::memory_order_relaxed);
			hostVisiblePeakUsedBytes.store(hostVisibleUsed, std::memory_order_relaxed);
			managedPeakBytes.store(managed, std::memory_order_relaxed);
		}

		// True while the Memory Diagnostics editor window is visible. Lets the renderer
		// skip the per-16-frame allocator-mutex snapshot + driver VRAM query when nothing
		// consumes them (the window is closed ~always).
		static inline std::atomic<bool> diagnosticsActive{false};

		// Staging ring buffer stats
		static inline std::atomic<uint64_t> stagingRingSize{0};
		static inline std::atomic<uint64_t> stagingRingUsed{0};
		static inline std::atomic<uint32_t> stagingPendingTransfers{0};
		static inline std::atomic<uint32_t> stagingOverflowCount{0};
	};

	// Configurable memory pool sizes (read at engine startup, editable from UI for next launch)
	struct MemoryPoolConfig {
		uint64_t deviceLocalBlockSizeMB = 256;
		uint64_t hostVisibleBlockSizeMB = 64;
		uint64_t stagingRingBufferSizeMB = 64;
		uint64_t dedicatedThresholdMB = 64;

		uint64_t deviceLocalBlockSize() const { return deviceLocalBlockSizeMB * 1024 * 1024; }
		uint64_t hostVisibleBlockSize() const { return hostVisibleBlockSizeMB * 1024 * 1024; }
		uint64_t stagingRingBufferSize() const { return stagingRingBufferSizeMB * 1024 * 1024; }
		uint64_t dedicatedThreshold() const { return dedicatedThresholdMB * 1024 * 1024; }

		// Singleton - loaded once at startup, editable from UI (applies on restart)
		static MemoryPoolConfig& instance() {
			static MemoryPoolConfig config;
			return config;
		}

		std::atomic<bool> dirty{false}; // True if UI changed values (needs restart to apply)
	};

}
