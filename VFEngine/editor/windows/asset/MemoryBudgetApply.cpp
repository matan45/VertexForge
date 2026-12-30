#include "MemoryBudgetApply.hpp"
#include "cpumem/CpuMemoryBudget.hpp"
#include "events/EventDispatcher.hpp"
#include "events/lifecycle/AssetLifecycleEvents.hpp"
#include "events/memory/CpuMemoryEvents.hpp"
#include <algorithm>
#include <cstdint>
#include <exception>
#include <format>

namespace windows
{
    std::string applyMemoryBudget(int budgetMB)
    {
        // Sets the load gate's budget and the asset budget together: with the asset budget alone, the gate could wait
        // for an eviction that never comes (VK-1434).
        events::memory::SetCpuMemoryBudgetCommand command;
        command.budgetBytes = static_cast<uint64_t>(std::clamp(budgetMB, 0, memory::maxBudgetMB)) * memory::bytesPerMB;
        try
        {
            auto& dispatcher = events::EventDispatcher::instance();
            if (dispatcher.execute(command))
                return {};

            const uint64_t usedBytes = dispatcher.query(events::lifecycle::QueryMemoryBudgetQuery{}).trackedBytes +
                                       dispatcher.query(events::memory::QueryCpuMemoryStatusQuery{}).reservedBytes;
            return std::format("Refused: {0} MB are in use. Set at least {0} MB, or 0 for no budget.",
                               memory::smallestBudgetMB(usedBytes));
        }
        catch (const std::exception& e)
        {
            return e.what();
        }
    }
}
