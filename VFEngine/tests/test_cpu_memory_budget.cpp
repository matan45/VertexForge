#include <doctest.h>
#include <cpumem/CpuMemoryBudget.hpp>
#include <cpumem/CpuMemoryManager.hpp>
#include <events/EventDispatcher.hpp>
#include <events/editor/EditorSettingsEvents.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/memory/CpuMemoryEvents.hpp>
#include <impl/memory/CpuMemoryServiceImpl.hpp>
#include <resource/AssetLifecycleManager.hpp>

#include "test_repo_scan_helpers.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// VK-1945: a CPU memory budget below the memory in use is refused, whoever asks for it.
namespace
{
    constexpr uint64_t MB = memory::bytesPerMB;

    struct BudgetFixture
    {
        static constexpr uint64_t requestId = 0xFFF5'0000'1945'0001ull;

        memory::CpuMemoryManager& manager = memory::CpuMemoryManager::instance();
        const uint64_t budgetBefore = manager.budget();
        std::vector<uint64_t> assetBudgets;
        std::vector<uint64_t> savedBudgets;
        services::CpuMemoryServiceImpl service;

        BudgetFixture()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            service.registerEventHandlers();
            dispatcher.registerCommandHandler<events::lifecycle::SetMemoryBudgetCommand>(
                [this](const events::lifecycle::SetMemoryBudgetCommand& command)
                { assetBudgets.push_back(command.totalBudgetBytes); });
            dispatcher.registerQueryHandler<events::editor::GetEditorSettingsQuery>(
                [](const events::editor::GetEditorSettingsQuery&) { return config::EditorPreferences{}; });
            dispatcher.registerCommandHandler<events::editor::SetEditorSettingsCommand>(
                [this](const events::editor::SetEditorSettingsCommand& command) -> bool
                {
                    savedBudgets.push_back(command.settings.memory.cpuMemoryBudgetBytes);
                    return true;
                });
        }
        ~BudgetFixture()
        {
            events::EventDispatcher::instance().clear();
            manager.releaseReservation(requestId);
            manager.setBudget(budgetBefore);
        }
        BudgetFixture(const BudgetFixture&) = delete;
        BudgetFixture& operator=(const BudgetFixture&) = delete;

        // What the gate counts as used: other cases may have left decoded assets behind.
        uint64_t usedBytes() const
        {
            return resource::AssetLifecycleManager::instance().getTotalTrackedBytes() +
                   manager.outstandingReservations();
        }

        bool setBudget(uint64_t bytes) const
        {
            events::memory::SetCpuMemoryBudgetCommand command;
            command.budgetBytes = bytes;
            return events::EventDispatcher::instance().execute(command);
        }
    };

    std::string codeOf(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        return repo_scan::stripComments(repo_scan::readFile(path));
    }
}

TEST_SUITE("CpuMemoryBudget")
{
    TEST_CASE("VK-1945: a budget holds what is in use, or is none at all")
    {
        CHECK(memory::smallestBudgetMB(0) == 0);
        CHECK(memory::smallestBudgetMB(1) == 1);
        CHECK(memory::smallestBudgetMB(100 * MB) == 100);
        CHECK(memory::smallestBudgetMB(100 * MB + 1) == 101);
        CHECK(memory::smallestBudgetMB(UINT64_MAX) == UINT64_MAX / MB + 1);

        CHECK(memory::budgetHolds(0, 100 * MB));
        CHECK(memory::budgetHolds(100 * MB, 100 * MB));
        CHECK_FALSE(memory::budgetHolds(100 * MB, 100 * MB + 1));
        CHECK_FALSE(memory::budgetHolds(99 * MB, 100 * MB));
        CHECK(memory::budgetHolds(MB, 0));
        // The number a refusal names is accepted.
        CHECK(memory::budgetHolds(memory::smallestBudgetMB(100 * MB + 1) * MB, 100 * MB + 1));
    }

    TEST_CASE("VK-1945: the command refuses a budget below the memory in use and changes nothing")
    {
        BudgetFixture fix;
        fix.manager.reserveUnconditional(BudgetFixture::requestId, 100 * MB);
        const uint64_t used = fix.usedBytes();
        REQUIRE(used >= 100 * MB);
        const uint64_t before = used + 500 * MB;
        fix.manager.setBudget(before);

        CHECK_FALSE(fix.setBudget(used - 1));
        CHECK(fix.manager.budget() == before);
        CHECK(fix.assetBudgets.empty());
        CHECK(fix.savedBudgets.empty());

        CHECK(fix.setBudget(used));
        CHECK(fix.manager.budget() == used);
        CHECK(fix.assetBudgets == std::vector<uint64_t>{used});
        CHECK(fix.savedBudgets == std::vector<uint64_t>{used});

        CHECK(fix.setBudget(0));
        CHECK(fix.manager.budget() == 0);
        CHECK(fix.savedBudgets == std::vector<uint64_t>{used, 0});
    }

    TEST_CASE("VK-1945: both windows set the budget through the function that shows a refusal")
    {
        for (const char* window : {"editor/windows/asset/AssetLifecycleWindow.cpp",
                                   "editor/windows/debug/MemoryDiagnosticsWindow.cpp"})
        {
            CAPTURE(window);
            const std::string code = codeOf(window);
            CHECK(code.find("applyMemoryBudget(") != std::string::npos);
            CHECK(code.find("SetCpuMemoryBudgetCommand") == std::string::npos);
        }
        // Every applied value saves the editor settings, so a drag applies only its last one.
        CHECK(codeOf("editor/windows/debug/MemoryDiagnosticsWindow.cpp").find("IsItemDeactivatedAfterEdit()") !=
              std::string::npos);
    }
}
