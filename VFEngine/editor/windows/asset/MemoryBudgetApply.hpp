#pragma once

#include <string>

namespace windows
{
    // VK-1945: sets the CPU memory budget (0 = none) and saves it. Returns why it was refused, or an empty text.
    std::string applyMemoryBudget(int budgetMB);
}
