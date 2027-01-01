#include <doctest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1984: the totals of the GPU memory were counted by whoever created a buffer or an image, and about 140 places free
// their memory without telling, so every window resize left 200 to 500 MB in the statistics. The memory manager derives
// them now. tests/gpu/test_gpu_readback.cpp checks the numbers on a real device.

namespace
{
    namespace fs = std::filesystem;

    fs::path engineFolder()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        return *root / "VFEngine";
    }

    // Without comments and without any whitespace, so the checks survive reformatting.
    std::string compact(const fs::path& path)
    {
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text from `signature` to the next member function of the manager.
    std::string managerBody(const std::string& signature)
    {
        const std::string code = compact(engineFolder() / "graphics" / "core" / "VulkanMemoryManager.cpp");
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find("VulkanMemoryManager::", start + signature.size());
        REQUIRE(end != std::string::npos);
        return code.substr(start, end - start);
    }

    bool isWritten(const std::string& code, const std::string& counter)
    {
        for (const char* write : {".store(", ".fetch_add(", ".fetch_sub(", ".exchange("})
        {
            if (code.find(counter + write) != std::string::npos) return true;
        }
        return false;
    }
}

TEST_SUITE("GpuMemoryCounters")
{
    TEST_CASE("VK-1984: only the memory manager writes the totals")
    {
        std::vector<std::string> writers;
        for (const char* module : {"core", "editor", "graphics", "import", "mcp", "plugin", "runtime", "services", "utilities"})
        {
            for (const auto& entry : fs::recursive_directory_iterator(engineFolder() / module))
            {
                const fs::path& path = entry.path();
                if (!entry.is_regular_file() || (path.extension() != ".cpp" && path.extension() != ".hpp")) continue;
                if (repo_scan::readFile(path).find("managedAllocat") == std::string::npos) continue;

                const std::string code = compact(path);
                if (isWritten(code, "managedAllocationCount") || isWritten(code, "managedAllocatedBytes"))
                    writers.push_back(path.filename().string());
            }
        }
        CHECK(writers == std::vector<std::string>{"VulkanMemoryManager.cpp"});
    }

    TEST_CASE("VK-1984: every allocation and every free brings the statistics up to date")
    {
        const std::string allocate = managerBody("VulkanAllocationVulkanMemoryManager::allocate(");
        CHECK(allocate.find("updateGlobalStats();returnallocation;}") != std::string::npos);
        // Only the empty request leaves early.
        CHECK(std::count(allocate.begin(), allocate.end(), '{') > 0);
        CHECK(allocate.find("return{};") < allocate.find("std::lock_guardlock(managerMutex);"));
        CHECK(allocate.find("returnallocateDedicated(") == std::string::npos);
        CHECK(allocate.find("returnallocateFromBlocks(") == std::string::npos);

        const std::string freed = managerBody("voidVulkanMemoryManager::free(");
        CHECK(freed.find("dedicatedAllocations.erase(it);updateGlobalStats();return;") != std::string::npos);
        CHECK(freed.find("allocation.block->free(allocation.offset,allocation.size);}updateGlobalStats();}") !=
              std::string::npos);
    }

    TEST_CASE("VK-1985: the driver's VRAM figures are renewed whether or not a window shows them")
    {
        // They stood still, or at 0, unless the Memory Diagnostics window was open. The status bar then counted only what
        // lies in shared blocks: 901 MB when the process held 7 GB.
        const std::string renderer = compact(engineFolder() / "graphics" / "core" / "RenderManager.cpp");
        CHECK(renderer.find("if((globalFrameCounter%64)==0){device.getMemoryManager().reclaimEmptyBlocks();"
                            "device.getMemoryManager().refreshVramBudget();}") != std::string::npos);

        const std::string statusBar = compact(engineFolder() / "editor" / "windows" / "StatusBar.cpp");
        CHECK(statusBar.find("vramUsageBytes") != std::string::npos);
        CHECK(statusBar.find("deviceLocalUsedBytes") == std::string::npos);
    }
}
