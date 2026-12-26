#pragma once
#include <cstdint>

// VK-1434: read-only OS process/system memory readout, for the Memory Diagnostics CPU tab and the memory_get MCP
// tool (VK-1817). Compares the total process working set (RSS) with the bytes the CpuMemory system actually tracks,
// i.e. how much RAM escapes the budget (third-party libraries, small heap allocations, fragmentation).
//
// The implementation is isolated in a .cpp so <windows.h>/<psapi.h> (and their min/max macros) never leak into the
// including translation unit.

namespace memory
{
    struct ProcessMemoryInfo
    {
        uint64_t workingSetBytes = 0;   // process resident set (0 if unavailable)
        uint64_t systemTotalBytes = 0;  // total physical RAM
        uint64_t systemAvailBytes = 0;  // available physical RAM
    };

    ProcessMemoryInfo queryProcessMemory();
}
