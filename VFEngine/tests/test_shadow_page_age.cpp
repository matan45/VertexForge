#include <doctest.h>

#include <render/shadow/ShadowPageAge.hpp>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>

// Two faults of the spot-light shadow pages, found in the review of VK-1816:
// - a page that was evicted and came back got another page's tile without being marked dirty, so it counted as cached
//   and showed the depth of the page that had the tile before;
// - a new light's pages are stamped with a frame in the future to keep them, but the unsigned subtraction wrapped, so
//   they were the first ones to go.
// ShadowSystem needs a Vulkan device, so the first is pinned as source text.

using render::shadow::shadowPageAge;

TEST_SUITE("ShadowPageAge")
{
    TEST_CASE("the age counts the frames since the last use")
    {
        CHECK(shadowPageAge(500, 500) == 0);
        CHECK(shadowPageAge(500, 499) == 1);
        CHECK(shadowPageAge(500, 440) == 60);
        CHECK(shadowPageAge(500, 0) == 500);
    }

    TEST_CASE("a stamp in the future has age 0 until it has passed")
    {
        constexpr uint32_t created = 500;
        constexpr uint32_t threshold = 60;
        constexpr uint32_t stamp = created + threshold + 120; // as ShadowSystem::allocateVSMPages stamps a new light

        CHECK(shadowPageAge(created, stamp) == 0);
        CHECK(shadowPageAge(stamp, stamp) == 0);
        CHECK(shadowPageAge(stamp + threshold, stamp) == threshold);
        CHECK(shadowPageAge(stamp + threshold + 1, stamp) > threshold);
        CHECK(shadowPageAge(0, UINT32_MAX) == 0);
    }

    TEST_CASE("a page that gets a new tile is rendered again")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const std::filesystem::path path = *root / "VFEngine" / "graphics" / "render" / "shadow" / "ShadowSystemFeedback.cpp";
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });

        // Both allocation functions, up to the end of the block that hands out the tile.
        const std::string newTile = "data.vsmPhysicalTiles[i]=tile;";
        int newTiles = 0;
        for (std::size_t at = code.find(newTile); at != std::string::npos; at = code.find(newTile, at + 1))
        {
            ++newTiles;
            const std::string block = code.substr(at, code.find('}', at) - at);
            CHECK_MESSAGE(block.find("data.vsmPageDirty[i]=true;") != std::string::npos, block);
        }
        CHECK(newTiles == 2);
        CHECK(code.find("frameCounter-data.vsmPageLastUsedFrame") == std::string::npos);
    }
}
