#include "print/Log.hpp"
#include "FrameTaskGraph.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/threading/TaskGraphEvents.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace {

	// Absolute high_resolution_clock ns: the epoch TaskGraphBuilder's task entries use, so stage and task
	// bars land on one timeline (consumers only take differences).
	uint64_t toEpochNs(std::chrono::high_resolution_clock::time_point time)
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
	}

}

namespace services {

	FrameTaskGraph::FrameTaskGraph() = default;
	FrameTaskGraph::~FrameTaskGraph() = default;

	void FrameTaskGraph::addTask(const std::string& name, std::function<void()> fn,
		threading::JobPriority priority, bool mainThread)
	{
		tasks.push_back({ name, std::move(fn), priority, mainThread });
	}

	void FrameTaskGraph::addDependency(const std::string& dependent, const std::string& dependency)
	{
		dependencies.push_back({ dependent, dependency });
	}

	void FrameTaskGraph::addExclusiveStage(const std::string& name, std::function<void()> fn)
	{
		exclusiveStages.push_back({ name, std::move(fn) });
	}

	bool FrameTaskGraph::compile()
	{
		const auto isStage = [this](const std::string& name) {
			return std::any_of(exclusiveStages.begin(), exclusiveStages.end(),
				[&name](const FrameTask& stage) { return stage.name == name; });
		};

		// VK-1820: a stage shares its name with no task and no other stage, so profile entries and
		// dependency names stay unambiguous.
		for (size_t i = 0; i < exclusiveStages.size(); ++i) {
			const std::string& stageName = exclusiveStages[i].name;
			const bool namesTask = std::any_of(tasks.begin(), tasks.end(),
				[&stageName](const FrameTask& task) { return task.name == stageName; });
			const bool namesEarlierStage = std::any_of(exclusiveStages.begin(),
				exclusiveStages.begin() + static_cast<std::ptrdiff_t>(i),
				[&stageName](const FrameTask& stage) { return stage.name == stageName; });
			if (namesTask || namesEarlierStage) {
				vfLogError("[FrameTaskGraph] '{}' is registered twice (exclusive stage and task, or two stages)",
					stageName);
				return false;
			}
		}

		threading::TaskGraphBuilder builder;

		// Map task names to handles
		std::unordered_map<std::string, threading::TaskHandle> handleMap;

		for (auto& task : tasks) {
			threading::TaskHandle handle;
			if (task.mainThread) {
				handle = builder.pinnedTask(task.name, task.fn, task.priority);
			}
			else {
				handle = builder.task(task.name, task.fn, task.priority);
			}
			handleMap[task.name] = handle;
		}

		// Wire dependencies
		for (auto& dep : dependencies) {
			auto depIt = handleMap.find(dep.dependent);
			auto reqIt = handleMap.find(dep.dependency);

			if (depIt == handleMap.end() || reqIt == handleMap.end()) {
				const std::string& missing = (depIt == handleMap.end()) ? dep.dependent : dep.dependency;
				if (isStage(missing)) {
					vfLogWarning("[FrameTaskGraph] '{}' is an exclusive stage: it already runs before every "
						"task, so the dependency '{}' -> '{}' is dropped", missing, dep.dependent, dep.dependency);
				}
				else if (depIt == handleMap.end()) {
					vfLogWarning("[FrameTaskGraph] Unknown dependent task: '{}'", dep.dependent);
				}
				else {
					vfLogWarning("[FrameTaskGraph] Unknown dependency task: '{}'", dep.dependency);
				}
				continue;
			}

			builder.depends(depIt->second, reqIt->second);
		}

		graph = builder.build();
		if (!graph) {
			vfLogError("[FrameTaskGraph] Failed to compile frame task graph");
			return false;
		}

		// Cache structure for queries
		cachedNames = graph->getTaskNames();
		cachedAdjacency = graph->getAdjacency();

		vfLogInfo("[FrameTaskGraph] Compiled with {} tasks", graph->getTaskCount());
		return true;
	}

	void FrameTaskGraph::execute()
	{
		if (!graph) return;

		const bool profilingEnabled = threading::TaskProfiler::instance().isEnabled();

		// VK-1820: the exclusive stages first, inline on this (main) thread. No task of the graph has started
		// yet and none can start before they return, and the render thread stays idle until the graph's
		// "Render" task wakes it. No try/catch: a throw from a task already terminates the process, and
		// swallowing one here would carry a half-done scene load into the frame.
		frameProfile.clear();
		for (const auto& stage : exclusiveStages) {
			if (!profilingEnabled) {
				stage.fn();
				continue;
			}
			const auto start = std::chrono::high_resolution_clock::now();
			stage.fn();
			const auto end = std::chrono::high_resolution_clock::now();

			threading::TaskProfileEntry entry;
			entry.name = stage.name;
			entry.threadId = 0;
			entry.startTimeNs = toEpochNs(start);
			entry.endTimeNs = toEpochNs(end);
			entry.priority = stage.priority;
			frameProfile.push_back(std::move(entry));
		}

		graph->execute(profilingEnabled);

		if (!profilingEnabled) return;

		const auto& graphProfile = graph->getProfileData();
		frameProfile.insert(frameProfile.end(), graphProfile.begin(), graphProfile.end());
		threading::TaskProfiler::instance().recordFrame(frameProfile);
		latestProfile = threading::TaskProfiler::instance().getLatestFrame();
	}

	const threading::FrameProfileSnapshot& FrameTaskGraph::getLatestProfile() const
	{
		return latestProfile;
	}

	const std::vector<std::string>& FrameTaskGraph::getTaskNames() const
	{
		return cachedNames;
	}

	const std::vector<std::vector<uint32_t>>& FrameTaskGraph::getAdjacency() const
	{
		return cachedAdjacency;
	}

	void FrameTaskGraph::registerEventHandlers()
	{
		auto& dispatcher = events::EventDispatcher::instance();

		dispatcher.registerQueryHandler<events::threading::GetTaskGraphProfileQuery>(
			[this](const events::threading::GetTaskGraphProfileQuery&) {
				return latestProfile;
			}
		);

		dispatcher.registerQueryHandler<events::threading::GetTaskGraphStatsQuery>(
			[](const events::threading::GetTaskGraphStatsQuery&) {
				return threading::TaskProfiler::instance().computeStats();
			}
		);

		dispatcher.registerQueryHandler<events::threading::GetTaskGraphStructureQuery>(
			[this](const events::threading::GetTaskGraphStructureQuery&) {
				events::threading::TaskGraphStructure structure;
				structure.taskNames = cachedNames;
				structure.adjacency = cachedAdjacency;
				return structure;
			}
		);

		dispatcher.registerCommandHandler<events::threading::SetTaskGraphProfilingEnabledCommand>(
			[](const events::threading::SetTaskGraphProfilingEnabledCommand& cmd) {
				threading::TaskProfiler::instance().setEnabled(cmd.enabled);
			}
		);

		dispatcher.registerQueryHandler<events::threading::IsTaskGraphProfilingEnabledQuery>(
			[](const events::threading::IsTaskGraphProfilingEnabledQuery&) {
				return threading::TaskProfiler::instance().isEnabled();
			}
		);
	}

	void FrameTaskGraph::unregisterEventHandlers()
	{
		auto& dispatcher = events::EventDispatcher::instance();
		dispatcher.unregisterQueryHandler<events::threading::GetTaskGraphProfileQuery>();
		dispatcher.unregisterQueryHandler<events::threading::GetTaskGraphStatsQuery>();
		dispatcher.unregisterQueryHandler<events::threading::GetTaskGraphStructureQuery>();
		dispatcher.unregisterCommandHandler<events::threading::SetTaskGraphProfilingEnabledCommand>();
		dispatcher.unregisterQueryHandler<events::threading::IsTaskGraphProfilingEnabledQuery>();
	}

}
