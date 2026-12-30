#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include "../graphics/core/StreamlineValidationFilter.hpp"

#include <cctype>
#include <filesystem>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>

// VK-1843: with DLSS Frame Generation on and validation enabled, Streamline 2.14.16's frame pacer fills the console
// with VUID-vkQueueSubmit2-semaphore-03868 for its own present semaphore, "nv.sl.dlss_g.cmdCtx.pacer.present-semaphore"
// (NVIDIA-RTX/Streamline issue #112). core::Device's debug callback dropped it by the 2.11.1 name
// "SL_present_semaphore", which no Streamline since 2.12 uses (every object is named "nv." + plugin + "." + detail), so
// it slipped through after the VK-1831 upgrade. The new filter (graphics/core/StreamlineValidationFilter.hpp) drops
// the layer's semaphore-signal VUIDs only when the signaled SEMAPHORE carries a DLSS-G name, so an engine semaphore
// misuse still reports, also on Streamline's queue. The filter is pure and tested here. VK-1819: it is one kind of rule
// in the table of graphics/core/ValidationMessages.hpp (test_validation_messages.cpp), which Device.cpp's debug callback
// asks; Device.cpp needs Vulkan, so that is pinned as source text. The last case checks the Streamline binaries still
// build the names the filter expects.

namespace
{
    namespace fs = std::filesystem;
    namespace slv = core::streamlinevalidation;

    // VkObjectType values (vulkan_core.h).
    constexpr int kQueueType = 4;
    constexpr int kSemaphoreType = 5;
    constexpr int kImageType = 10;

    constexpr std::string_view kSubmit2Vuid = "VUID-vkQueueSubmit2-semaphore-03868";
    constexpr std::string_view kSubmitVuid = "VUID-vkQueueSubmit-pSignalSemaphores-00067";

    const slv::ObjectName kPacerPresentSemaphore{kSemaphoreType, "nv.sl.dlss_g.cmdCtx.pacer.present-semaphore"};
    const slv::ObjectName kPacerQueue{kQueueType, "nv.sl.dlss_g.cmdQ.pacer"};

    // Whether the filter drops a message with this VUID and these pObjects.
    bool dropped(std::string_view vuid, std::initializer_list<slv::ObjectName> objects)
    {
        return slv::isDlssGSemaphoreSignalError(vuid,
                                                std::span<const slv::ObjectName>(objects.begin(), objects.size()));
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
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

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // The text from `signature` to the next `next` (or to the end of the file).
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
}

TEST_SUITE("StreamlineValidationFilter")
{
    TEST_CASE("VK-1843: DLSS-G's pacer signaling its present semaphore again is dropped, through either submit path")
    {
        CHECK(dropped(kSubmit2Vuid, {kPacerPresentSemaphore, kPacerQueue}));
        CHECK(dropped(kSubmitVuid, {kPacerPresentSemaphore, kPacerQueue}));
        CHECK(dropped(kSubmit2Vuid, {kPacerQueue, kPacerPresentSemaphore})); // the order of pObjects does not matter
        // Any semaphore DLSS-G names counts.
        CHECK(dropped(kSubmit2Vuid, {{kSemaphoreType, "nv.sl.dlss_g.cmdCtx.swapchain.acquire-semaphore.0"}}));
    }

    TEST_CASE("VK-1843: an engine semaphore still reports, also when Streamline's queue signals it")
    {
        CHECK_FALSE(dropped(kSubmit2Vuid, {{kSemaphoreType, ""}, kPacerQueue})); // the engine names no Vulkan object
        CHECK_FALSE(dropped(kSubmit2Vuid, {{kSemaphoreType, "RenderFinished"}, kPacerQueue}));
        CHECK_FALSE(dropped(kSubmitVuid, {{kSemaphoreType, ""}, {kQueueType, ""}}));
        // A DLSS-G name on anything but a semaphore does not count.
        CHECK_FALSE(dropped(kSubmit2Vuid, {kPacerQueue}));
        CHECK_FALSE(dropped(kSubmit2Vuid, {{kImageType, "nv.sl.dlss_g.tex2d.fake-swapchain-buffer"}}));
        CHECK_FALSE(dropped(kSubmit2Vuid, {}));
    }

    TEST_CASE("VK-1843: only a semaphore whose name starts with the DLSS-G prefix counts")
    {
        for (const std::string name : {"nv.sl.common.clone.tagVolatile.0.1", "nv.sl.dlss_g",
                                       "NV.SL.DLSS_G.cmdCtx.pacer.present-semaphore",
                                       "sl.dlss_g.cmdCtx.pacer.present-semaphore",
                                       "x.nv.sl.dlss_g.cmdCtx.pacer.present-semaphore", "SL_present_semaphore",
                                       "nv.ngx.dlssg.present-semaphore"})
        {
            CAPTURE(name);
            CHECK_FALSE(dropped(kSubmit2Vuid, {{kSemaphoreType, name}}));
        }
    }

    TEST_CASE("VK-1843: only the layer's semaphore-signal VUIDs are dropped")
    {
        for (const std::string vuid : {"VUID-vkQueueBindSparse-pSignalSemaphores-01115",
                                       "VUID-vkQueueSubmit2-semaphore-03873", "",
                                       "VUID-VkImageViewCreateInfo-usage-02275", "VUID-vkQueueSubmit2-semaphore-03868 ",
                                       "vuid-vkqueuesubmit2-semaphore-03868"})
        {
            CAPTURE(vuid);
            CHECK_FALSE(slv::isSemaphoreSignalVuid(vuid));
            CHECK_FALSE(dropped(vuid, {kPacerPresentSemaphore}));
        }
        CHECK(slv::isSemaphoreSignalVuid(kSubmit2Vuid));
        CHECK(slv::isSemaphoreSignalVuid(kSubmitVuid));
    }

    TEST_CASE("VK-1940: an object is Streamline's when its name starts with the prefix of every Streamline name")
    {
        const auto streamlines = [](std::initializer_list<slv::ObjectName> objects)
        { return slv::hasStreamlineObject(std::span<const slv::ObjectName>(objects.begin(), objects.size())); };

        CHECK(streamlines({{kImageType, "nv.sl.dlss.tex2d.mvec"}}));
        CHECK(streamlines({{kImageType, "nv.sl.common.clone.tagVolatile.0.1"}}));
        CHECK(streamlines({kPacerQueue})); // any type
        CHECK(streamlines({{kQueueType, ""}, {kImageType, "nv.sl.chi.buffer"}}));

        CHECK_FALSE(streamlines({}));
        CHECK_FALSE(streamlines({{kImageType, ""}, {kQueueType, ""}})); // the engine names no Vulkan object
        for (const std::string name : {"nv.slx.image", "nv.sl", "NV.SL.dlss", "sl.dlss.image", "x.nv.sl.dlss"})
        {
            CAPTURE(name);
            CHECK_FALSE(streamlines({{kImageType, name}}));
        }
        CHECK(slv::kDlssGObjectPrefix.starts_with(slv::kStreamlineObjectPrefix));
    }

    TEST_CASE("VK-1843: the filter's constants, and its header needs no Vulkan")
    {
        REQUIRE(slv::kSemaphoreSignalVuids.size() == 2);
        CHECK(slv::kSemaphoreSignalVuids[0] == kSubmit2Vuid);
        CHECK(slv::kSemaphoreSignalVuids[1] == kSubmitVuid);
        CHECK(slv::kDlssGObjectPrefix == std::string_view("nv.sl.dlss_g."));
        CHECK(slv::kSemaphoreObjectType == kSemaphoreType);

        const std::string header =
            compactSource(fs::path("VFEngine") / "graphics" / "core" / "StreamlineValidationFilter.hpp");
        CHECK(header.find("#include<vulkan") == std::string::npos);
    }

    TEST_CASE("VK-1843: Device's debug callback reaches the filter through the rule table; the 2.11.1 names are gone")
    {
        const fs::path folder = fs::path("VFEngine") / "graphics" / "core";
        const std::string code = compactSource(folder / "Device.cpp");
        const std::string table = compactSource(folder / "ValidationMessages.hpp");
        CHECK(countOccurrences(code, "#include\"ValidationMessages.hpp\"") == 1);
        CHECK(countOccurrences(code, "static_assert(core::streamlinevalidation::kSemaphoreObjectType=="
                                     "static_cast<int>(VK_OBJECT_TYPE_SEMAPHORE));") == 1);

        const std::string callback = bodyOf(code, "staticVKAPI_ATTRVkBool32VKAPI_CALLdebugCallback(", "namespacecore{");
        // Every pObjects entry with its type and name (a null name is an unnamed object).
        const size_t objectsRead =
            callback.find("objects.push_back({static_cast<int>(object.objectType),textOf(object.pObjectName)});");
        const size_t asked = callback.find("->record(");
        REQUIRE(objectsRead != std::string::npos);
        REQUIRE(asked != std::string::npos);
        CHECK(objectsRead < asked);
        CHECK(countOccurrences(code, "isDlssGSemaphoreSignalError(") == 0);
        CHECK(countOccurrences(table, "isDlssGSemaphoreSignalError(") == 1);
        CHECK(countOccurrences(table, "hasStreamlineObject(") == 1);

        // The filter decides by the semaphore's name, never by the message text.
        CHECK(callback.find("nv.sl.") == std::string::npos);
        CHECK(table.find("nv.sl.") == std::string::npos);
        // The 2.11.1 names match nothing since Streamline 2.12.
        for (const std::string dead : {"SL_present_semaphore", "sl.tag.", "sl.dlssg.fake-swapchain-buffer"})
        {
            CAPTURE(dead);
            CHECK(code.find(dead) == std::string::npos);
            CHECK(table.find(dead) == std::string::npos);
        }
    }

    TEST_CASE("VK-1843: the Streamline binaries still build the DLSS-G names the filter expects")
    {
        // A tripwire for the next Streamline upgrade: the VK-1831 one renamed the present semaphore silently.
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const fs::path folder = *root / "dependencies" / "streamline" / "bin" / "x64" / "development";
        const fs::path common = folder / "sl.common.dll";
        const fs::path dlssG = folder / "sl.dlss_g.dll";
        if (!fs::exists(common) || !fs::exists(dlssG))
        {
            MESSAGE("skipped: the Streamline SDK binaries are not in " << folder.string());
            return;
        }

        using namespace std::string_view_literals;
        const auto holds = [](const std::string& bytes, std::string_view needle)
        { return bytes.find(needle) != std::string::npos; };

        // sl.common appends ".present-semaphore" to a command context's name (sl.chi/vulkan.cpp); 2.11.1 used
        // "SL_present_semaphore".
        const std::string commonBytes = repo_scan::readFile(common);
        CHECK(holds(commonBytes, ".present-semaphore\0"sv));
        CHECK_FALSE(holds(commonBytes, "SL_present_semaphore"sv));

        // sl.dlss_g names its objects "nv." + "sl.dlss_g" + "." + detail (SL_COMPOSE_NAME), here its pacer context
        // and queue.
        const std::string dlssGBytes = repo_scan::readFile(dlssG);
        CHECK(holds(dlssGBytes, "\0nv.\0"sv));
        CHECK(holds(dlssGBytes, "sl.dlss_g\0"sv));
        CHECK(holds(dlssGBytes, "cmdCtx.pacer\0"sv));
        CHECK(holds(dlssGBytes, "cmdQ.pacer\0"sv));
    }
}
