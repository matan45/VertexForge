#pragma once
#include "TaskGraph.hpp"

#include <vector>
#include <string>
#include <cstdint>
#include <mutex>

namespace threading {

	struct TaskProfileStats {
		std::string name;
		double avgDurationUs = 0.0;
		double minDurationUs = 0.0;
		double maxDurationUs = 0.0;
	};

	struct FrameProfileSnapshot {
		std::vector<TaskProfileEntry> entries;
		uint64_t frameDurationNs = 0;
	};

	// Editor-only task names excluded from the viewport-equivalent frame total.
	// Runtime's task graph contains none of these.
	inline constexpr const char* kEditorOnlyTaskNames[] = { "ImGuiDraw" };

	// Duration of a single named task in the snapshot (0 if absent / incomplete).
	VF_THREADING_API uint64_t taskDurationNs(const FrameProfileSnapshot& snapshot, const char* taskName);

	// frameDurationNs minus the summed durations of all editor-only tasks.
	VF_THREADING_API uint64_t viewportFrameDurationNs(const FrameProfileSnapshot& snapshot);

	// VK-1945: the timeline rows of work that is timed outside the task graph. They follow all threads of the
	// JobSystem, so they never share a row with one. getMaxThreadId() + 1 is no substitute: it is 1 before the first
	// recorded frame, and these entries raise it.
	enum class ProfilerLane : uint32_t { AnimGather, RenderThread };
	VF_THREADING_API uint32_t profilerLaneId(ProfilerLane lane);

#pragma warning(push)
#pragma warning(disable: 4251) // std::mutex/std::vector members crossing the DLL boundary
	class VF_THREADING_API TaskProfiler {
	public:
		static constexpr size_t MAX_HISTORY = 120;

		static TaskProfiler& instance();

		void setEnabled(bool enabled);

		// Whether frames are recorded: the user's switch is on, or a capture is alive.
		bool isEnabled() const;
		// The user's switch alone (setEnabled).
		bool isSwitchedOn() const;

		// VK-1817: a capture records without touching the user's switch. Captures nest and may start and end on any
		// thread. The history is cleared when nothing records any more. Use TaskProfilerCapture.
		void beginCapture();
		void endCapture();

		// Opens a frame: entries appended until recordFrame() belong to that frame, not to the last recorded one.
		void beginFrame();

		// Record one frame's profile data
		void recordFrame(const std::vector<TaskProfileEntry>& entries);

		// Get the most recent frame snapshot
		FrameProfileSnapshot getLatestFrame() const;

		// Get the full history ring buffer (physical ring order)
		std::vector<FrameProfileSnapshot> getHistory() const;

		// Get the full history ordered oldest -> newest (for timeline frame-scrubbing).
		std::vector<FrameProfileSnapshot> getHistoryChronological() const;

		// Compute per-task statistics across the history
		std::vector<TaskProfileStats> computeStats() const;

		// Add entries measured outside the frame graph (render thread, timings inside a task) to the open frame, or to
		// the most recent snapshot when no frame is open.
		void appendToLatestFrame(const std::vector<TaskProfileEntry>& entries);

		// Get the thread count seen in profiling data
		uint32_t getMaxThreadId() const;

	private:
		TaskProfiler() = default;

		// The caller holds the mutex.
		bool isRecording() const;
		void clearUnlessRecording();

		mutable std::mutex mutex;
		std::vector<FrameProfileSnapshot> history;
		std::vector<TaskProfileEntry> frameEntries; // appended to the open frame
		size_t writeIndex = 0;
		bool wrapped = false;
		uint32_t maxThreadId = 0;
		uint32_t captures = 0;
		bool enabled = false;
		bool frameOpen = false;
	};
#pragma warning(pop)

	// Records frames for its lifetime (VK-1817). See TaskProfiler::beginCapture.
	class TaskProfilerCapture {
	public:
		TaskProfilerCapture() { TaskProfiler::instance().beginCapture(); }
		~TaskProfilerCapture() { TaskProfiler::instance().endCapture(); }

		TaskProfilerCapture(const TaskProfilerCapture&) = delete;
		TaskProfilerCapture& operator=(const TaskProfilerCapture&) = delete;
	};

}
