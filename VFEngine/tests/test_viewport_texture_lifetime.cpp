#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1983: OffScreenViewPort::recreate() frees the ImGui textures of the viewport while the draw data of the frame may still
// name one. Two of its callers skipped one ImGui frame for that, the DLSS settings did not. And the editor's render service
// kept a copy of the texture, which outlived it while the viewport did not render. Needs a device, so pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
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

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const std::size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const std::size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        std::size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const std::size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }
}

TEST_SUITE("ViewportTextureLifetime")
{
    TEST_CASE("VK-1983: every recreate of the viewport drops its texture and skips one ImGui frame")
    {
        const std::string code = compactSource("graphics/render/OffScreenViewPort.cpp");
        checkInOrder(bodyOf(code, "voidOffScreenViewPort::recreate()", "OffScreenViewPort::getPresentImage("),
                     {"ImGui_ImplVulkan_RemoveTexture(", "renderedTexture=nullptr;",
                      "core::RenderManager::requestSkipImguiNextFrame();", "cleanupOffscreenResources();"});
        // recreate() alone asks for it, so none of its callers can forget to.
        CHECK(countOccurrences(code, "requestSkipImguiNextFrame();") == 1);

        checkInOrder(bodyOf(code, "OffScreenViewPort::render(", "voidOffScreenViewPort::setAsyncComputeManager("),
                     {"tickDynamicResolution();", "device.submitGraphics(", "renderedTexture=presentDisplayImage?",
                      "returnrenderedTexture;"});
    }

    TEST_CASE("VK-1983: the editor asks for the viewport texture every frame and keeps no copy")
    {
        const std::string header = compactSource("services/impl/render/EditorRenderServiceImpl.hpp");
        CHECK(header.find("lastViewportHandle") == std::string::npos);
        CHECK(countOccurrences(header, "ViewportTextureHandle") == 2); // the two functions that return one

        const std::string code = compactSource("services/impl/render/EditorRenderServiceImpl.cpp");
        CHECK(countOccurrences(code, "offScreenProvider->getRenderedTexture()") == 1);
        const std::string get = bodyOf(code, "EditorRenderServiceImpl::getViewportTexture(){",
                                       "ViewportTextureHandleEditorRenderServiceImpl::currentViewportTexture()");
        CHECK(countOccurrences(get, "returncurrentViewportTexture();") == 2);
    }
}
