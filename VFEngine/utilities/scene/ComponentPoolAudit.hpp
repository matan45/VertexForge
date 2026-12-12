#pragma once
#include <entt/entt.hpp>

#include <string>
#include <unordered_set>
#include <vector>

namespace scene
{
    // VK-1825: finds EnTT pools created after a point. Reading the pool map through a const registry never creates a
    // pool. Not thread-safe: call it only while nothing else touches the registry.
    class ComponentPoolAudit
    {
    public:
        // Accepts every pool that exists now; collectNew() then reports only pools created after this call.
        void arm(const entt::registry& registry);

        bool isArmed() const { return armed; }

        // The type names of the pools created since the last arm() or collectNew(), in pool-map order. Each pool is
        // reported once: it joins the known set.
        std::vector<std::string> collectNew(const entt::registry& registry);

    private:
        std::unordered_set<entt::id_type> known;
        bool armed = false;
    };

    // The process-wide tripwire on scene::EntityRegistry. Debug and Development builds only: both are no-ops in
    // Release. Main thread only.
    namespace poolAudit
    {
        // FrameTaskGraph::execute calls this right before the graph's tasks start, after the exclusive stages: pools
        // created up to here (MCP drain, stages, startup) are accepted.
        void armBeforeFrameTasks();

        // MainLoop::run calls this right after beginFrame(), the first point where the render thread is idle and no
        // task runs. Logs an error once for each pool created since armBeforeFrameTasks(): by a frame task, by the
        // render thread, or by main-thread work after execute(). Such a pool raced the other threads.
        void reportPoolsCreatedSinceArm();
    }
}
