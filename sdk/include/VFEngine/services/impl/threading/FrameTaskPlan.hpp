#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace services {

	// VK-1822..1826: how a frame task touches scene::EntityRegistry. EnTT has no locking, so a task that changes the
	// registry's structure must never run beside another task that touches the registry.
	enum class RegistryAccess : uint8_t {
		// Never touches the registry, directly or through anything it dispatches or publishes to.
		None,
		// Reads or writes components of entities that already exist, through pools that already exist (every engine
		// pool is created at startup, VK-1825).
		Shared,
		// May create or destroy entities, emplace or remove components, or create a pool; or runs code the engine
		// cannot audit: scripts (also through the script event bridges, which call mType inline from the publishing
		// task), plugins, editor UI.
		Structural,
	};

	// Declare a dependency: `dependent` runs after `dependency`.
	struct FrameTaskDependency {
		std::string dependent;
		std::string dependency;
	};

	// What checkFrameTaskPlan needs to know about one task.
	struct FrameTaskDecl {
		std::string name;
		RegistryAccess access = RegistryAccess::Structural;
		// The task that wakes the render thread, which then walks the registry until the next frame begins. It counts
		// as Structural, may have no dependents, and a graph has at most one.
		bool renderHandoff = false;
	};

	struct FrameTaskFinding {
		enum class Kind : uint8_t {
			StageNameClash,             // task = the name shared by a stage and a task, or by two stages
			DuplicateTask,              // task = the name registered twice
			SecondRenderHandoff,        // task = the second handoff, other = the first
			UnknownTask,                // task = the unknown name, other = the dependency as "dependent -> dependency"
			SelfDependency,             // task = the task, other = the dependency
			Cycle,                      // other = the tasks left in the cycle, comma-separated
			RenderHandoffHasDependents, // task = the handoff, other = a task that depends on it
			RenderHandoffUnordered,     // task = the handoff, other = a task touching the registry that is not before it
			UnorderedRegistryAccess,    // task = the Structural task, other = the task it may overlap
			DependencyOnStage,          // task = the stage, other = the dependency (a warning: the dependency is dropped)
		};

		Kind kind = Kind::DuplicateTask;
		std::string task;
		std::string other;

		bool isError() const { return kind != Kind::DependencyOnStage; }
	};

	// A resolved dependency: indices into the checked task list.
	struct FrameTaskEdge {
		uint32_t dependency = 0;
		uint32_t dependent = 0;
	};

	struct FrameTaskPlanResult {
		// Errors and warnings, in the order they were found.
		std::vector<FrameTaskFinding> findings;
		// The dependencies between tasks, deduplicated, in registration order; filled only when ok().
		std::vector<FrameTaskEdge> edges;

		bool ok() const;
		size_t errorCount() const;
	};

	// Checks a frame graph before it is built, without logging and without the job system:
	// - names: a stage named like a task or another stage, a duplicate task name, a second render handoff;
	// - dependencies: an unknown name, a self-dependency, a cycle (a dependency that names a stage is a warning and is
	//   dropped: the stage already runs before every task);
	// - the render handoff has no dependents;
	// - every Structural task (the handoff included) is ordered, by a path either way, with every task whose access is
	//   not None. There is no exemption for two main-thread tasks: thread 0 can start a pinned task while it waits
	//   inside another one (enkiTS WaitforTask runs pinned tasks first), so they can still interleave.
	FrameTaskPlanResult checkFrameTaskPlan(std::span<const FrameTaskDecl> tasks,
		std::span<const std::string> stageNames,
		std::span<const FrameTaskDependency> dependencies);

	// One line describing a finding, for the log.
	std::string describeFinding(const FrameTaskFinding& finding);

}
