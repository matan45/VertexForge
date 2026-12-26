#pragma once
#include "FrameTaskPlan.hpp"
#include "threading/TaskGraph.hpp"
#include "threading/TaskGraphBuilder.hpp"
#include "threading/TaskProfiler.hpp"

#include <functional>
#include <string>
#include <vector>
#include <memory>

namespace services {

	struct FrameTask {
		std::string name;
		std::function<void()> fn;
		threading::JobPriority priority = threading::JobPriority::NORMAL;
		bool mainThread = false;
		RegistryAccess access = RegistryAccess::Structural;
		bool renderHandoff = false;
	};

	class FrameTaskGraph {
	public:
		FrameTaskGraph();
		~FrameTaskGraph();

		// Add a task to the frame graph. `access` says how the task touches the entity registry (FrameTaskPlan.hpp);
		// compile() refuses a Structural task that is unordered with another task that touches the registry
		// (VK-1822..1826). There is no default: every task states its access.
		void addTask(const std::string& name, RegistryAccess access, std::function<void()> fn,
			threading::JobPriority priority = threading::JobPriority::NORMAL,
			bool mainThread = false);

		// The task that wakes the render thread (a worker task). The render thread then walks the registry until the
		// next frame begins, so compile() requires that nothing depends on this task and that every task touching the
		// registry runs before it. At most one per graph.
		void addRenderHandoff(const std::string& name, std::function<void()> fn);

		// Declare dependency: dependent runs after dependency
		void addDependency(const std::string& dependent, const std::string& dependency);

		// VK-1820: work that must never overlap any task of the graph (a scene load creates and destroys
		// entities and EnTT pools, and EnTT has no locking). execute() runs every stage inline on its
		// calling thread (the main thread: TaskGraph::execute is main-thread-only), in registration order,
		// before it starts any task of the graph. A stage is not part of the DAG: name it in no dependency.
		// The profile records it as a thread-0 entry under its name.
		void addExclusiveStage(const std::string& name, std::function<void()> fn);

		// Build the graph from the registered tasks and dependencies.
		// Must be called after all addTask/addDependency calls. Checks the graph first (checkFrameTaskPlan) and logs
		// every finding; on any error it returns false and builds nothing, so execute() then runs nothing at all.
		bool compile();

		// Execute the frame graph (blocks until all tasks complete)
		void execute();

		// Get the latest profile data
		const threading::FrameProfileSnapshot& getLatestProfile() const;

		// Get the graph structure for visualization
		const std::vector<std::string>& getTaskNames() const;
		const std::vector<std::vector<uint32_t>>& getAdjacency() const;

		// Register CQRS event handlers for editor queries
		void registerEventHandlers();
		void unregisterEventHandlers();

	private:
		std::vector<FrameTask> tasks;
		std::vector<FrameTaskDependency> dependencies;
		std::vector<FrameTask> exclusiveStages;

		// Scratch for a profiled frame: the stages' entries, then the graph's.
		std::vector<threading::TaskProfileEntry> frameProfile;

		std::unique_ptr<threading::TaskGraph> graph;
		threading::FrameProfileSnapshot latestProfile;

		// Cached for structure queries
		std::vector<std::string> cachedNames;
		std::vector<std::vector<uint32_t>> cachedAdjacency;
	};

}
