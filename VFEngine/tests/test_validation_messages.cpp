#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include "../graphics/core/ValidationMessages.hpp"

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// VK-1819: the validation messages the engine drops, as one rule table that also counts them. The table is pinned
// literally: a new rule hides messages, so it must be a deliberate change here too. Device.cpp needs Vulkan, so its use
// of the table is pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    namespace vm = core::validationmessages;
    using core::streamlinevalidation::ObjectName;

    // VkObjectType values.
    constexpr int semaphoreType = 5;
    constexpr int commandBufferType = 6;
    constexpr int imageType = 10;
    constexpr std::string_view submit2Vuid = "VUID-vkQueueSubmit2-semaphore-03868";
    constexpr std::string_view layoutVuid = "VUID-vkCmdDraw-None-09600"; // rule 4
    constexpr std::string_view unknownVuid = "VUID-vkCmdDispatch-None-08114";

    // What such a message carries when Streamline copies one of its own images.
    constexpr std::array<ObjectName, 2> streamlineCopy{
        {{commandBufferType, ""}, {imageType, "nv.sl.dlss.tex2d.mvec"}}};

    // The index of the matching rule, or -1.
    int matched(std::string_view vuid, std::initializer_list<ObjectName> objects = {})
    {
        const std::optional<std::size_t> rule =
            vm::matchRule(vuid, std::span<const ObjectName>(objects.begin(), objects.size()));
        return rule.has_value() ? static_cast<int>(*rule) : -1;
    }

    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        std::size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("ValidationMessages")
{
    TEST_CASE("the rules are exactly these, in this order")
    {
        struct Expected
        {
            vm::RuleKind kind;
            std::string_view pattern;
        };
        constexpr std::array<Expected, 10> expected{{
            {vm::RuleKind::Vuid, "VUID-VkDeviceCreateInfo-pNext-04748"},
            {vm::RuleKind::StreamlineObject, "VUID-VkImageViewCreateInfo-usage-02275"},
            {vm::RuleKind::StreamlineObject, "VUID-vkCmdBindDescriptorSets-pDescriptorSets-06563"},
            {vm::RuleKind::StreamlineObject, "VUID-vkCmdDrawIndexed-None-08600"},
            {vm::RuleKind::StreamlineObject, "VUID-vkCmdDraw-None-09600"},
            {vm::RuleKind::StreamlineObject, "VUID-VkImageMemoryBarrier-oldLayout-01197"},
            {vm::RuleKind::StreamlineObject, "VUID-VkImageMemoryBarrier-image-03320"},
            {vm::RuleKind::StreamlineObject, "VUID-VkImageViewCreateInfo-image-12397"},
            {vm::RuleKind::DlssGSemaphore, "VUID-vkQueueSubmit2-semaphore-03868"},
            {vm::RuleKind::DlssGSemaphore, "VUID-vkQueueSubmit-pSignalSemaphores-00067"},
        }};

        REQUIRE(vm::rules.size() == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            CAPTURE(i);
            CHECK(vm::rules[i].kind == expected[i].kind);
            CHECK(vm::rules[i].pattern == expected[i].pattern);
            CHECK_FALSE(vm::rules[i].reason.empty());
        }
    }

    TEST_CASE("a VUID rule matches its whole VUID only")
    {
        for (std::size_t i = 0; i < vm::rules.size(); ++i)
        {
            if (vm::rules[i].kind != vm::RuleKind::Vuid) continue;
            const std::string vuid(vm::rules[i].pattern);
            CAPTURE(vuid);
            CHECK(matched(vuid) == static_cast<int>(i));
            CHECK(matched(vuid + " ") == -1);
        }
        CHECK(matched("") == -1);
        CHECK(matched(unknownVuid) == -1);
    }

    TEST_CASE("the semaphore rules need a DLSS-G semaphore among the objects")
    {
        const ObjectName pacer{semaphoreType, "nv.sl.dlss_g.cmdCtx.pacer.present-semaphore"};
        CHECK(matched(submit2Vuid, {pacer}) == 8);
        CHECK(matched("VUID-vkQueueSubmit-pSignalSemaphores-00067", {pacer}) == 9);
        CHECK(matched(submit2Vuid, {{semaphoreType, ""}}) == -1); // the engine names no Vulkan object
        CHECK(matched(submit2Vuid, {{semaphoreType, "nv.sl.dlss.present-semaphore"}}) == -1); // another plugin's
        CHECK(matched(submit2Vuid) == -1);
        // The name counts only for the semaphore VUIDs.
        CHECK(matched(unknownVuid, {pacer}) == -1);
    }

    TEST_CASE("VK-1940: a Streamline rule needs an object that Streamline created")
    {
        for (std::size_t i = 1; i < 8; ++i)
        {
            const std::string vuid(vm::rules[i].pattern);
            CAPTURE(vuid);
            CHECK(matched(vuid) == -1);
            CHECK(matched(vuid, {{commandBufferType, ""}, {imageType, ""}}) == -1); // the engine's own mistake
            CHECK(matched(vuid, {{commandBufferType, ""}, {imageType, "nv.sl.dlss.tex2d.mvec"}}) == static_cast<int>(i));
            CHECK(matched(vuid, {{imageType, "nv.slx"}}) == -1);
            CHECK(matched(vuid, {{imageType, "sl.tag"}}) == -1);
            CHECK(matched(vuid + " ", {{imageType, "nv.sl.dlss.tex2d.mvec"}}) == -1);
        }
        CHECK(matched(unknownVuid, {{imageType, "nv.sl.dlss.tex2d.mvec"}}) == -1);
    }

    TEST_CASE("VK-1980: a view of an engine image with the mistakes of the DLSS-G views is still logged")
    {
        const std::array<ObjectName, 1> engineImage{{{imageType, ""}}};
        const std::array<ObjectName, 1> fakeSwapchainImage{
            {{imageType, "nv.sl.dlss_g.tex2d.fake-swapchain-buffer"}}};
        for (const std::string_view vuid :
             {"VUID-VkImageViewCreateInfo-usage-02275", "VUID-VkImageViewCreateInfo-image-12397"})
        {
            CAPTURE(vuid);
            vm::MessageLog messages;
            CHECK(messages.record(vm::Severity::Error, vuid, fakeSwapchainImage, "a") == vm::Action::Drop);
            CHECK(messages.snapshot().loggedErrors == 0);
            CHECK(messages.record(vm::Severity::Error, vuid, engineImage, "b") == vm::Action::Log);
            CHECK(messages.snapshot().loggedErrors == 1);
        }
    }

    TEST_CASE("VK-1940: a leaked object and an unknown descriptor set are logged")
    {
        vm::MessageLog messages;
        CHECK(messages.record(vm::Severity::Error, "VUID-vkDestroyDevice-device-05137", {},
                              "VkImage 0x1[] has not been destroyed") == vm::Action::Log);
        CHECK(messages.record(vm::Severity::Error, "VUID-vkCmdBindDescriptorSets-pDescriptorSets-parameter", {},
                              "Couldn't find VkDescriptorSet Object 0x1 in Object Tracking") == vm::Action::Log);
        CHECK(messages.snapshot().loggedErrors == 2);
    }

    TEST_CASE("a dropped message is counted with the first text of its rule")
    {
        vm::MessageLog messages;
        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy, "first") == vm::Action::Drop);
        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy, "second") == vm::Action::Drop);
        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy, "third") == vm::Action::Drop);

        vm::Snapshot state = messages.snapshot();
        CHECK(state.suppressed[4].count == 3);
        CHECK(state.suppressed[4].sample == "first");
        CHECK_FALSE(state.suppressed[4].limitReached);
        CHECK(state.loggedErrors == 0);

        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy,
                              "fourth (Warning - This VUID has now been reported 10 times, which is the "
                              "duplicate_message_limit value, this will be the last time reporting it).") ==
              vm::Action::Drop);
        state = messages.snapshot();
        CHECK(state.suppressed[4].count == 4);
        CHECK(state.suppressed[4].sample == "first");
        CHECK(state.suppressed[4].limitReached);
        // Only its own rule.
        CHECK(state.suppressed[3].count == 0);
        CHECK(state.suppressed[5].count == 0);
        CHECK_FALSE(state.suppressed[5].limitReached);
    }

    TEST_CASE("a message no rule matches is logged and counted by severity")
    {
        vm::MessageLog messages;
        CHECK(messages.record(vm::Severity::Error, unknownVuid, {}, "a") == vm::Action::Log);
        CHECK(messages.record(vm::Severity::Error, unknownVuid, {}, "b") == vm::Action::Log);
        CHECK(messages.record(vm::Severity::Warning, "", {}, "c") == vm::Action::Log);
        CHECK(messages.record(vm::Severity::Info, "", {}, "d") == vm::Action::Log);

        const vm::Snapshot state = messages.snapshot();
        CHECK(state.loggedErrors == 2);
        CHECK(state.loggedWarnings == 1);
        for (const vm::RuleCount& rule : state.suppressed)
        {
            CHECK(rule.count == 0);
        }

        // An engine semaphore under the DLSS-G VUID.
        const std::array<ObjectName, 1> engineSemaphore{{{semaphoreType, ""}}};
        CHECK(messages.record(vm::Severity::Error, submit2Vuid, engineSemaphore, "e") == vm::Action::Log);
        CHECK(messages.snapshot().loggedErrors == 3);
    }

    TEST_CASE("while suppressed messages are logged they are still counted as suppressed")
    {
        vm::MessageLog messages;
        CHECK_FALSE(messages.snapshot().logSuppressed);
        CHECK_FALSE(messages.setLogSuppressed(true)); // returns the previous value
        CHECK(messages.snapshot().logSuppressed);

        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy, "a") == vm::Action::LogSuppressed);
        CHECK(messages.record(vm::Severity::Error, unknownVuid, {}, "b") == vm::Action::Log);
        CHECK(messages.snapshot().suppressed[4].count == 1);
        CHECK(messages.snapshot().loggedErrors == 1);

        CHECK(messages.setLogSuppressed(false));
        CHECK(messages.record(vm::Severity::Error, layoutVuid, streamlineCopy, "c") == vm::Action::Drop);
        CHECK(messages.snapshot().suppressed[4].count == 2);
    }

    TEST_CASE("messages from several threads are all counted")
    {
        vm::MessageLog messages;
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t)
        {
            threads.emplace_back(
                [&messages]()
                {
                    for (int i = 0; i < 1000; ++i)
                    {
                        messages.record(vm::Severity::Error, i % 2 == 0 ? layoutVuid : unknownVuid, streamlineCopy, "x");
                    }
                });
        }
        threads.clear(); // joins

        const vm::Snapshot state = messages.snapshot();
        CHECK(state.suppressed[4].count == 2000);
        CHECK(state.loggedErrors == 2000);
    }

    TEST_CASE("Device's debug callback decides through the table and nothing else")
    {
        const fs::path folder = fs::path("VFEngine") / "graphics" / "core";
        const std::string code = compactSource(folder / "Device.cpp");

        const std::size_t start = code.find("staticVKAPI_ATTRVkBool32VKAPI_CALLdebugCallback(");
        REQUIRE(start != std::string::npos);
        const std::size_t end = code.find("namespacecore{", start);
        REQUIRE(end != std::string::npos);
        const std::string callback = code.substr(start, end - start);

        CHECK(callback.find("VUID-") == std::string::npos);
        CHECK(countOccurrences(callback, "->record(") == 1);
        // One early return for a dropped message, one at the end.
        CHECK(countOccurrences(callback, "returnVK_FALSE;") == 2);
        CHECK(callback.find("if(action==Action::Drop){returnVK_FALSE;}") != std::string::npos);

        CHECK(countOccurrences(code, "createInfo.pUserData=&validationMessages;") == 1);
        // Inline in the header it would report "not compiled in" outside the Graphics project (Utilities.hpp's debug).
        CHECK(countOccurrences(code, "ValidationReportDevice::validationReport()const{") == 1);

        // The callback writes into it until the instance is gone.
        const std::string header = compactSource(folder / "Device.hpp");
        const std::size_t messages = header.find("validationmessages::MessageLogvalidationMessages;");
        const std::size_t instance = header.find("vk::UniqueInstanceinstance{nullptr};");
        REQUIRE(messages != std::string::npos);
        REQUIRE(instance != std::string::npos);
        CHECK(messages < instance);
    }
}
