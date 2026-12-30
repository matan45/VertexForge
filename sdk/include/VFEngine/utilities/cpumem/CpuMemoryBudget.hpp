#pragma once

#include <cstdint>

// VK-1945: the one rule for a new CPU memory budget, shared by the command handler, the editor windows and MCP.
namespace memory
{
    inline constexpr uint64_t bytesPerMB = 1024ull * 1024ull;
    inline constexpr int maxBudgetMB = 65536;

    // The smallest budget, in whole MB, that holds what is in use.
    constexpr uint64_t smallestBudgetMB(uint64_t usedBytes)
    {
        return usedBytes / bytesPerMB + (usedBytes % bytesPerMB != 0 ? 1 : 0);
    }

    // Below the memory in use, loads would wait for memory that is never freed. 0 = no budget.
    constexpr bool budgetHolds(uint64_t budgetBytes, uint64_t usedBytes)
    {
        return budgetBytes == 0 || budgetBytes >= usedBytes;
    }
}
