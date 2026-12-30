#include "print/Log.hpp"
#include "FrameTaskGraph.hpp"
#include "scene/ComponentPoolAudit.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/threading/TaskGraphEvents.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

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

	void FrameTaskGraph::addTask(const std::string& name, RegistryAccess access, std::function<void()> fn,
		threading::JobPriority priority, bool mainThread)
	{
		tasks.push_back({ name, std::move(fn), priority, mainThread, access, false });
	}

	void FrameTaskGraph::addRenderHandoff(const std::string& name, std::function<void()> fn)
	{
		tasks.push_back({ name, std::move(fn), threading::JobPriority::NORMAL, false, RegistryAccess::Structural, true });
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
		// A refused compile leaves no graph, whatever an earlier compile built: execute() then runs nothing.
		graph.reset();
		cachedNames.clear();
		cachedAdjacency.clear();

		std::vector<FrameTaskDecl> decls;
		decls.reserve(tasks.size());
		for (const auto& task : tasks) {
			decls.push_back({ task.name, task.access, task.renderHandoff });
		}
		std::vector<std::string> stageNames;
		stageNames.reserve(exclusiveStages.size());
		for (const auto& stage : exclusiveStages) {
			stageNames.push_back(stage.name);
		}

		// VK-1820 / VK-1822..1826: names, dependencies and registry ordering are checked before anything is built.
		const FrameTaskPlanResult plan = checkFrameTaskPlan(decls, stageNames, dependencies);
		for (const auto& finding : plan.findings) {
			if (finding.isError()) {
				vfLogError("[FrameTaskGraph] {}", describeFinding(finding));
			}
			else {
				vfLogWarning("[FrameTaskGraph] {}", describeFinding(finding));
			}
		}
		if (!plan.ok()) {
			vfLogError("[FrameTaskGraph] Refused to compile the frame task graph: {} error(s) above",
				plan.errorCount());
			return false;
		}

		threading::TaskGraphBuilder builder;

		// Handles in registration order: checkFrameTaskPlan's edges index the same list.
		std::vector<threading::TaskHandle> handles;
		handles.reserve(tasks.size());
		for (auto& task : tasks) {
			if (task.mainThread) {
				handles.push_back(builder.pinnedTask(task.name, task.fn, task.priority));
			}
			else {
				handles.push_back(builder.task(task.name, task.fn, task.priority));
			}
		}

		for (const FrameTaskEdge& edge : plan.edges) {
			builder.depends(handles[edge.dependent], handles[edge.dependency]);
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
		if (profilingEnabled) {
			threading::TaskProfiler::instance().beginFrame();
		}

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

		// VK-1825 (Debug/Development): pools created up to here (startup, the MCP drain, the stages) are accepted;
		// MainLoop reports any pool created from here until the next frame begins.
		scene::poolAudit::armBeforeFrameTasks();

		graph->execute(profilingEnabled);

		if (!profilingEnabled) return;

		const auto& graphProfile = graph->getProfileData();
		frameProfile.insert(frameProfile.end(), graphProfile.begin(), graphProfile.end());
		threading::TaskProfiler::instance().recordFrame(frameProfile);
	}

	threading::FrameProfileSnapshot FrameTaskGraph::getLatestProfile() const
	{
		return threading::TaskProfiler::instance().getLatestFrame();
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
			[](const events::threading::GetTaskGraphProfileQuery&) {
				// Read at query time: the render thread adds its entry after recordFrame().
				return threading::TaskProfiler::instance().getLatestFrame();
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
				return threading::TaskProfiler::instance().isSwitchedOn();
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
