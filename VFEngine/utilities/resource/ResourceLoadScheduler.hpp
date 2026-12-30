#pragma once
#include "ResourceLoadTypes.hpp"
#include "AssetTypes.hpp"
#include "CancellationToken.hpp"
#include "../asset/AssetGUID.hpp"
#include <mutex>
#include <atomic>
#include <chrono>
#include <queue>
#include <unordered_map>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>
#include <glm/glm.hpp>

namespace resource {

	struct LoadRequest
	{
		uint64_t requestId = 0;
		asset::AssetGUID guid;
		float computedPriority = 0.0f;
		LoadHint hint;
		CancellationToken::Ptr cancellation;
		LoadProgress::Ptr progress;
		std::function<void()> executeLoad;
		// Display label for loads without a database entry (e.g. shaders);
		// asset loads resolve their name from the GUID in the UI
		std::string debugName;
		std::chrono::steady_clock::time_point submitTime;

		// VK-1434: feeds the CPU pre-load memory gate in dispatchPending().
		// estimatedBytes is a conservative pre-decode RAM estimate (0 => ungated).
		AssetType assetType = AssetType::COUNT;
		uint64_t estimatedBytes = 0;

		bool operator<(const LoadRequest& other) const
		{
			return computedPriority < other.computedPriority; // max-heap: higher priority on top
		}
	};

	struct InFlightLoad
	{
		uint64_t requestId = 0;
		asset::AssetGUID guid;
		float computedPriority = 0.0f;
		CancellationToken::Ptr cancellation;
		LoadProgress::Ptr progress;
		std::string debugName;
		std::chrono::steady_clock::time_point submitTime;
		std::chrono::steady_clock::time_point dispatchTime;
		std::future<void> future;
		AssetType assetType = AssetType::COUNT;
	};

	// Snapshot of a pending or in-flight load for the profiler UI
	struct ActiveLoadInfo
	{
		uint64_t requestId = 0;
		asset::AssetGUID guid;
		std::string debugName;
		float computedPriority = 0.0f;
		LoadStage stage = LoadStage::Pending;
		float fraction = 0.0f;
		float queueWaitMs = 0.0f; // pending: time queued so far; in-flight: final queue wait
		float runMs = 0.0f;       // in-flight: time executing so far
		// VK-1592: COUNT for type-less loads (shaders); the UI renders those as "-"
		AssetType assetType = AssetType::COUNT;
	};

	// Finished load (completed/failed/cancelled) kept in a small ring for
	// the profiler UI's recent-loads table and IO throughput estimate
	struct CompletedLoadRecord
	{
		uint64_t requestId = 0;
		asset::AssetGUID guid;
		std::string debugName;
		LoadStage finalStage = LoadStage::Completed;
		float queueWaitMs = 0.0f;
		float loadMs = 0.0f;
		uint64_t bytes = 0;
		// VK-1592: kept LAST so the existing aggregate recordCompletion({...}) call sites,
		// which pass seven initialisers, still compile (this one value-initialises to COUNT)
		AssetType assetType = AssetType::COUNT;
	};

	class ResourceLoadScheduler
	{
	public:
		static constexpr size_t kCompletionHistory = 256;

		static ResourceLoadScheduler& instance();

		void init(const ResourceSchedulerConfig& cfg = {});
		void shutdown();

		// Submit a load request; returns the assigned request ID
		uint64_t submit(LoadRequest request);

		// World streaming: re-prioritize the pending loads by camera distance and dispatch them
		void update(const glm::vec3& cameraPosition);

		// VK-1817: once per frame on the main thread, World mode or not. Closes the per-frame counters, and starts the
		// loads that no finishing load starts: those the memory gate held back until something else freed memory.
		void pump();

		// Cancel a pending or in-flight load by GUID
		bool cancel(const asset::AssetGUID& guid);

		// VK-1592: re-tag a still-pending request with a new hint, for a load whose urgency
		// changed after submission (a prefetched world sector promoted into the activate ring
		// while its read was still queued). Deliberately a no-op once the load has dispatched -
		// the work is already running, and preempting it would cost more than it saves.
		// Returns true if a pending request with this GUID was found.
		bool reprioritize(const asset::AssetGUID& guid, const LoadHint& hint);

		// VK-1939: a caller with a stronger importance joined this waiting load. Starts it at once when that is enough:
		// Critical passes the cap and the memory gate. Never lowers. By request, not by GUID: after a rewrite the old
		// and the new load of one asset may both be waiting. False when it is not waiting any more, or needs no raise.
		bool raiseImportance(uint64_t requestId, LoadImportance importance);

		// Cancel all pending loads
		void cancelAll();

		// The per-frame counters are those of the last pumped frame.
		SchedulerStats getStats() const;

		// Profiler UI snapshots
		std::vector<ActiveLoadInfo> getActiveLoads() const;
		std::vector<CompletedLoadRecord> getRecentCompletions() const;

		// Progress handle of a pending or in-flight load (null when idle)
		LoadProgress::Ptr findProgress(const asset::AssetGUID& guid) const;

		// Compute priority from hint and camera position
		static float computePriority(const LoadHint& hint, const glm::vec3& cameraPos);

	private:
		// VK-1817: how a finished job reaches the scheduler. The jobs share it, so it outlives the scheduler: at exit a
		// job can end after the statics of this binary are destroyed.
		struct FinishLink
		{
			std::timed_mutex mutex; // locked before the scheduler's mutex, never inside it
			std::atomic<bool> dispatchWaiting{ false }; // a finished load waits for the mutex and will poll
			ResourceLoadScheduler* scheduler = nullptr;
		};

		ResourceLoadScheduler();
		~ResourceLoadScheduler();
		ResourceLoadScheduler(const ResourceLoadScheduler&) = delete;
		ResourceLoadScheduler& operator=(const ResourceLoadScheduler&) = delete;

		void dispatchPending();
		void pollCompletions();
		// Runs on the job's thread, which holds no lock of the scheduler
		void onLoadFinished();
		void recordCompletion(CompletedLoadRecord record);

		ResourceSchedulerConfig config;
		mutable std::mutex mutex;

		// Pending requests not yet dispatched (keyed by requestId for re-prioritization)
		std::unordered_map<uint64_t, LoadRequest> pendingRequests;

		// In-flight loads currently executing in the thread pool
		std::vector<InFlightLoad> inFlightLoads;

		// Recent terminal loads, ring buffer
		std::vector<CompletedLoadRecord> completionHistory;
		size_t completionNext = 0;

		std::atomic<uint64_t> nextRequestId{ 1 };
		glm::vec3 lastCameraPosition{ 0.0f };

		// Per-frame stats: counted since the last pump(), and those pump() closed
		uint32_t completedThisFrame = 0;
		uint32_t cancelledThisFrame = 0;
		uint32_t completedLastFrame = 0;
		uint32_t cancelledLastFrame = 0;
		std::atomic<bool> initialized{ false };
		// From shutdown() to the next init(). Not the same as !initialized: a DLL's private scheduler is never
		// initialized, and its loads must start each other too.
		std::atomic<bool> stopping{ false };
		std::shared_ptr<FinishLink> finishLink;
	};

}
