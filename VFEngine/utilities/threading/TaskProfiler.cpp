#include "TaskProfiler.hpp"
#include "JobSystem.hpp"

#include <algorithm>
#include <unordered_map>
#include <limits>

namespace threading {

	namespace {

		// From the earliest start to the latest end of the finished entries.
		uint64_t spanNs(const std::vector<TaskProfileEntry>& entries)
		{
			uint64_t minStart = std::numeric_limits<uint64_t>::max();
			uint64_t maxEnd = 0;
			for (const auto& e : entries) {
				if (e.endTimeNs > 0) {
					minStart = std::min(minStart, e.startTimeNs);
					maxEnd = std::max(maxEnd, e.endTimeNs);
				}
			}
			return (maxEnd > minStart) ? (maxEnd - minStart) : 0;
		}

	}

	TaskProfiler& TaskProfiler::instance()
	{
		static TaskProfiler inst;
		return inst;
	}

	void TaskProfiler::setEnabled(bool enabledValue)
	{
		std::lock_guard<std::mutex> lock(mutex);
		enabled = enabledValue;
		clearUnlessRecording();
	}

	bool TaskProfiler::isEnabled() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return isRecording();
	}

	bool TaskProfiler::isSwitchedOn() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return enabled;
	}

	void TaskProfiler::beginCapture()
	{
		std::lock_guard<std::mutex> lock(mutex);
		++captures;
	}

	void TaskProfiler::endCapture()
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (captures > 0) --captures;
		clearUnlessRecording();
	}

	bool TaskProfiler::isRecording() const
	{
		return enabled || captures > 0;
	}

	void TaskProfiler::clearUnlessRecording()
	{
		if (isRecording()) return;

		history.clear();
		writeIndex = 0;
		wrapped = false;
		maxThreadId = 0;
		frameEntries.clear();
		frameOpen = false;
	}

	void TaskProfiler::beginFrame()
	{
		std::lock_guard<std::mutex> lock(mutex);
		frameEntries.clear();
		frameOpen = isRecording();
	}

	void TaskProfiler::recordFrame(const std::vector<TaskProfileEntry>& entries)
	{
		std::lock_guard<std::mutex> lock(mutex);

		// Checked under the lock: a capture that ends on another thread just before this must not find one stray frame
		// in the history it cleared.
		if (!isRecording()) return;

		FrameProfileSnapshot snapshot;
		snapshot.entries.reserve(entries.size() + frameEntries.size());
		snapshot.entries.insert(snapshot.entries.end(), entries.begin(), entries.end());
		snapshot.entries.insert(snapshot.entries.end(), frameEntries.begin(), frameEntries.end());
		frameEntries.clear();
		frameOpen = false;

		snapshot.frameDurationNs = spanNs(snapshot.entries);

		// Track max thread ID
		for (auto& e : snapshot.entries) {
			maxThreadId = std::max(maxThreadId, e.threadId);
		}

		if (history.size() < MAX_HISTORY) {
			history.push_back(std::move(snapshot));
		}
		else {
			history[writeIndex] = std::move(snapshot);
		}
		writeIndex = (writeIndex + 1) % MAX_HISTORY;
		if (history.size() >= MAX_HISTORY) wrapped = true;
	}

	FrameProfileSnapshot TaskProfiler::getLatestFrame() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (history.empty()) return {};
		size_t idx = (writeIndex == 0) ? (history.size() - 1) : (writeIndex - 1);
		return history[idx];
	}

	std::vector<FrameProfileSnapshot> TaskProfiler::getHistory() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return history;
	}

	std::vector<FrameProfileSnapshot> TaskProfiler::getHistoryChronological() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (!wrapped)
		{
			// Not yet wrapped: physical push_back order is already oldest -> newest.
			return history;
		}
		// Wrapped: the slot about to be overwritten (writeIndex) holds the oldest
		// frame; walk forward with wrap-around to reach the newest at writeIndex-1.
		std::vector<FrameProfileSnapshot> result;
		result.reserve(history.size());
		for (size_t i = 0; i < history.size(); ++i)
		{
			result.push_back(history[(writeIndex + i) % history.size()]);
		}
		return result;
	}

	std::vector<TaskProfileStats> TaskProfiler::computeStats() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (history.empty()) return {};

		// Accumulate per-task stats across all frames
		struct Accumulator {
			double sum = 0.0;
			double minVal = std::numeric_limits<double>::max();
			double maxVal = 0.0;
			uint32_t count = 0;
		};
		std::unordered_map<std::string, Accumulator> accum;

		for (auto& frame : history) {
			for (auto& entry : frame.entries) {
				if (entry.endTimeNs == 0) continue;
				double durationUs = static_cast<double>(entry.endTimeNs - entry.startTimeNs) / 1000.0;
				auto& a = accum[entry.name];
				a.sum += durationUs;
				a.minVal = std::min(a.minVal, durationUs);
				a.maxVal = std::max(a.maxVal, durationUs);
				a.count++;
			}
		}

		std::vector<TaskProfileStats> result;
		result.reserve(accum.size());
		for (auto& [name, a] : accum) {
			TaskProfileStats stats;
			stats.name = name;
			stats.avgDurationUs = (a.count > 0) ? (a.sum / a.count) : 0.0;
			stats.minDurationUs = (a.count > 0) ? a.minVal : 0.0;
			stats.maxDurationUs = a.maxVal;
			result.push_back(std::move(stats));
		}

		// Sort by average duration (descending)
		std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
			return a.avgDurationUs > b.avgDurationUs;
		});

		return result;
	}

	void TaskProfiler::appendToLatestFrame(const std::vector<TaskProfileEntry>& entries)
	{
		if (entries.empty()) return;

		std::lock_guard<std::mutex> lock(mutex);
		if (!isRecording()) return;

		if (frameOpen)
		{
			// Measured while the frame runs: recordFrame() adds it to this frame. The newest snapshot is the previous
			// frame, whose duration it would stretch into this one.
			frameEntries.insert(frameEntries.end(), entries.begin(), entries.end());
			return;
		}
		if (history.empty()) return;

		size_t idx = (writeIndex == 0) ? (history.size() - 1) : (writeIndex - 1);
		auto& snapshot = history[idx];

		for (auto& e : entries)
		{
			snapshot.entries.push_back(e);
			maxThreadId = std::max(maxThreadId, e.threadId);
		}

		// Recompute frame duration to include render thread
		snapshot.frameDurationNs = spanNs(snapshot.entries);
	}

	uint32_t TaskProfiler::getMaxThreadId() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return maxThreadId;
	}

	uint32_t profilerLaneId(ProfilerLane lane)
	{
		// 0 threads before the JobSystem starts, and row 0 is the main thread's.
		return std::max(JobSystem::instance().getThreadCount(), 1u) + static_cast<uint32_t>(lane);
	}

	uint64_t taskDurationNs(const FrameProfileSnapshot& snapshot, const char* taskName)
	{
		for (const auto& e : snapshot.entries)
			if (e.endTimeNs > e.startTimeNs && e.name == taskName)
				return e.endTimeNs - e.startTimeNs;
		return 0;
	}

	uint64_t viewportFrameDurationNs(const FrameProfileSnapshot& snapshot)
	{
		uint64_t editorNs = 0;
		for (const char* name : kEditorOnlyTaskNames)
			editorNs += taskDurationNs(snapshot, name);
		return (snapshot.frameDurationNs > editorNs) ? (snapshot.frameDurationNs - editorNs) : 0;
	}

}
