#include "FrameTaskPlan.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <queue>
#include <set>
#include <utility>

namespace {

	using services::FrameTaskFinding;
	using services::RegistryAccess;
	using Kind = services::FrameTaskFinding::Kind;

	// A set of task indices, one bit per task (no limit on the task count).
	class TaskBits {
	public:
		explicit TaskBits(size_t count) : words((count + 63) / 64, 0) {}

		void set(size_t index) { words[index / 64] |= uint64_t{ 1 } << (index % 64); }
		bool test(size_t index) const { return ((words[index / 64] >> (index % 64)) & uint64_t{ 1 }) != 0; }

		void merge(const TaskBits& other)
		{
			for (size_t i = 0; i < words.size(); ++i) {
				words[i] |= other.words[i];
			}
		}

	private:
		std::vector<uint64_t> words;
	};

	std::string dependencyText(const services::FrameTaskDependency& dependency)
	{
		return "'" + dependency.dependent + "' -> '" + dependency.dependency + "'";
	}

	bool touchesRegistry(RegistryAccess access)
	{
		return access != RegistryAccess::None;
	}

}

namespace services {

	bool FrameTaskPlanResult::ok() const
	{
		return errorCount() == 0;
	}

	size_t FrameTaskPlanResult::errorCount() const
	{
		return static_cast<size_t>(std::count_if(findings.begin(), findings.end(),
			[](const FrameTaskFinding& finding) { return finding.isError(); }));
	}

	FrameTaskPlanResult checkFrameTaskPlan(std::span<const FrameTaskDecl> tasks,
		std::span<const std::string> stageNames,
		std::span<const FrameTaskDependency> dependencies)
	{
		FrameTaskPlanResult result;
		const auto report = [&result](Kind kind, std::string task, std::string other = {}) {
			result.findings.push_back({ kind, std::move(task), std::move(other) });
		};

		// The first task with this name (a duplicate name is an error, so later copies never matter).
		const auto taskIndex = [&tasks](const std::string& name) -> std::optional<uint32_t> {
			for (size_t i = 0; i < tasks.size(); ++i) {
				if (tasks[i].name == name) {
					return static_cast<uint32_t>(i);
				}
			}
			return std::nullopt;
		};
		const auto isStage = [&stageNames](const std::string& name) {
			return std::find(stageNames.begin(), stageNames.end(), name) != stageNames.end();
		};

		// Names. A stage shares its name with no task and no other stage, so profile entries and dependency names
		// stay unambiguous (VK-1820); a duplicate task name would bind every dependency to one copy and leave the
		// other running unordered (VK-1826).
		for (size_t i = 0; i < stageNames.size(); ++i) {
			bool clash = taskIndex(stageNames[i]).has_value();
			for (size_t j = 0; j < i && !clash; ++j) {
				clash = stageNames[j] == stageNames[i];
			}
			if (clash) {
				report(Kind::StageNameClash, stageNames[i]);
			}
		}

		std::optional<uint32_t> handoff;
		for (size_t i = 0; i < tasks.size(); ++i) {
			bool duplicate = false;
			for (size_t j = 0; j < i && !duplicate; ++j) {
				duplicate = tasks[j].name == tasks[i].name;
			}
			if (duplicate) {
				report(Kind::DuplicateTask, tasks[i].name);
			}
			if (tasks[i].renderHandoff) {
				if (handoff) {
					report(Kind::SecondRenderHandoff, tasks[i].name, tasks[*handoff].name);
				}
				else {
					handoff = static_cast<uint32_t>(i);
				}
			}
		}

		// Dependencies. Each side is resolved on its own: an unknown name is an error even when the other side is a
		// stage; a dependency between a task and a stage (or two stages) is dropped with a warning.
		std::set<std::pair<uint32_t, uint32_t>> seenEdges;
		std::vector<FrameTaskEdge> edges;
		for (const FrameTaskDependency& dependency : dependencies) {
			const std::optional<uint32_t> dependent = taskIndex(dependency.dependent);
			const std::optional<uint32_t> required = taskIndex(dependency.dependency);
			const bool dependentIsStage = !dependent && isStage(dependency.dependent);
			const bool requiredIsStage = !required && isStage(dependency.dependency);

			bool unknown = false;
			if (!dependent && !dependentIsStage) {
				report(Kind::UnknownTask, dependency.dependent, dependencyText(dependency));
				unknown = true;
			}
			if (!required && !requiredIsStage) {
				report(Kind::UnknownTask, dependency.dependency, dependencyText(dependency));
				unknown = true;
			}
			if (unknown) {
				continue;
			}

			if (dependentIsStage || requiredIsStage) {
				report(Kind::DependencyOnStage, dependentIsStage ? dependency.dependent : dependency.dependency,
					dependencyText(dependency));
				continue;
			}

			if (*dependent == *required) {
				report(Kind::SelfDependency, dependency.dependent, dependencyText(dependency));
				continue;
			}

			if (seenEdges.insert({ *required, *dependent }).second) {
				edges.push_back({ *required, *dependent });
			}
		}

		if (!result.ok()) {
			return result;
		}

		// Topological order (Kahn). Whatever is left with predecessors afterwards lies on or after a cycle.
		const size_t count = tasks.size();
		std::vector<std::vector<uint32_t>> successors(count);
		std::vector<uint32_t> inDegree(count, 0);
		for (const FrameTaskEdge& edge : edges) {
			successors[edge.dependency].push_back(edge.dependent);
			++inDegree[edge.dependent];
		}

		std::vector<uint32_t> order;
		order.reserve(count);
		std::queue<uint32_t> ready;
		for (uint32_t i = 0; i < count; ++i) {
			if (inDegree[i] == 0) {
				ready.push(i);
			}
		}
		while (!ready.empty()) {
			const uint32_t node = ready.front();
			ready.pop();
			order.push_back(node);
			for (uint32_t next : successors[node]) {
				if (--inDegree[next] == 0) {
					ready.push(next);
				}
			}
		}

		if (order.size() != count) {
			std::string remaining;
			for (uint32_t i = 0; i < count; ++i) {
				if (inDegree[i] != 0) {
					if (!remaining.empty()) {
						remaining += ", ";
					}
					remaining += "'" + tasks[i].name + "'";
				}
			}
			report(Kind::Cycle, {}, std::move(remaining));
			return result;
		}

		// The render thread walks the registry from the handoff until the next frame begins, so nothing may run
		// after the handoff.
		if (handoff) {
			for (uint32_t next : successors[*handoff]) {
				report(Kind::RenderHandoffHasDependents, tasks[*handoff].name, tasks[next].name);
			}
		}

		// reach[u] = every task that runs after u (its descendants), built in reverse topological order.
		std::vector<TaskBits> reach(count, TaskBits(count));
		for (auto it = order.rbegin(); it != order.rend(); ++it) {
			const uint32_t node = *it;
			for (uint32_t next : successors[node]) {
				reach[node].set(next);
				reach[node].merge(reach[next]);
			}
		}

		const auto accessOf = [&tasks](size_t index) {
			return tasks[index].renderHandoff ? RegistryAccess::Structural : tasks[index].access;
		};
		for (size_t i = 0; i < count; ++i) {
			for (size_t j = i + 1; j < count; ++j) {
				const RegistryAccess first = accessOf(i);
				const RegistryAccess second = accessOf(j);
				const bool mustBeOrdered = (first == RegistryAccess::Structural && touchesRegistry(second)) ||
					(second == RegistryAccess::Structural && touchesRegistry(first));
				if (!mustBeOrdered || reach[i].test(j) || reach[j].test(i)) {
					continue;
				}
				if (tasks[i].renderHandoff || tasks[j].renderHandoff) {
					const size_t handoffIndex = tasks[i].renderHandoff ? i : j;
					const size_t other = (handoffIndex == i) ? j : i;
					report(Kind::RenderHandoffUnordered, tasks[handoffIndex].name, tasks[other].name);
					continue;
				}
				const size_t structural = (first == RegistryAccess::Structural) ? i : j;
				const size_t other = (structural == i) ? j : i;
				report(Kind::UnorderedRegistryAccess, tasks[structural].name, tasks[other].name);
			}
		}

		if (result.ok()) {
			result.edges = std::move(edges);
		}
		return result;
	}

	std::string describeFinding(const FrameTaskFinding& finding)
	{
		const std::string task = "'" + finding.task + "'";
		const std::string other = "'" + finding.other + "'";
		switch (finding.kind) {
		case Kind::StageNameClash:
			return task + " is registered twice (an exclusive stage and a task, or two stages)";
		case Kind::DuplicateTask:
			return "task " + task + " is registered twice: every dependency would bind one copy and the other would "
				"run unordered";
		case Kind::SecondRenderHandoff:
			return task + " is a second render handoff (" + other + " already is one): only one task may wake the "
				"render thread";
		case Kind::UnknownTask:
			return "the dependency " + finding.other + " names " + task + ", which is neither a task nor an "
				"exclusive stage";
		case Kind::SelfDependency:
			return task + " depends on itself (" + finding.other + ")";
		case Kind::Cycle:
			return "the dependencies form a cycle; these tasks could not be ordered: " + finding.other;
		case Kind::RenderHandoffHasDependents:
			return other + " depends on the render handoff " + task + ": it would run beside the render thread, "
				"which walks the registry until the next frame begins";
		case Kind::RenderHandoffUnordered:
			return other + " touches the registry but does not run before the render handoff " + task + ": the "
				"render thread walks the registry from then on, so make " + other + " a dependency of " + task;
		case Kind::UnorderedRegistryAccess:
			return task + " may create or destroy entities but is unordered with " + other + ", which also touches "
				"the registry: add a dependency either way, or make one of them an exclusive stage";
		case Kind::DependencyOnStage:
			return task + " is an exclusive stage: it already runs before every task, so the dependency " +
				finding.other + " is dropped";
		}
		return task;
	}

}
