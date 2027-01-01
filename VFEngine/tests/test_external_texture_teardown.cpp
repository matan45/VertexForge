#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1895: a render texture or plugin texture that went away gave its billboard descriptor sets, UI slots and material
// slots back while the previous frame could still read them. Every one of these paths waits for the GPU anyway, so the
// descriptors now go after that wait. It needs a device, so the order is pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }
}

TEST_SUITE("ExternalTextureTeardown")
{
    TEST_CASE("VK-1895: a render texture's descriptors go after its images, which wait for the GPU")
    {
        const std::string adapter = compactSource("core/adapters/render/RenderTextureAdapter.cpp");
        checkInOrder(bodyOf(adapter, "voidRenderTextureAdapter::destroyRenderTexture(", "voidRenderTextureAdapter::updateCamera("),
                     {"it->second->cleanUp();", "releaseDescriptors(id);", "controllers.erase(it);"});
        // An unchanged size waits for nothing, and nothing is dropped then.
        checkInOrder(bodyOf(adapter, "voidRenderTextureAdapter::resize(", "voidRenderTextureAdapter::setEnabled("),
                     {"if(!controller||(w==controller->getWidth()&&h==controller->getHeight()))return;",
                      "controller->resize(w,h);", "releaseDescriptors(id);"});
        // UI images and billboards by name, mesh materials by id. Nothing else drops them.
        checkInOrder(bodyOf(adapter, "voidRenderTextureAdapter::releaseDescriptors(", "RenderTextureAdapter::createRenderTexture("),
                     {"passHandler->unregisterExternalTexture(rendertexture::textureKey(id));", "gpu->releaseRenderTexture(id);"});
        CHECK(adapter.find("unregisterExternalTexture(") == adapter.rfind("unregisterExternalTexture("));

        // VK-1964: the new images first. When they cannot be made, the old ones are still there, with their size.
        const std::string controller = compactSource("graphics/controllers/RenderTextureController.cpp");
        const std::string resize = bodyOf(controller, "voidRenderTextureController::resize(", "lastRenderedHandle=nullptr;");
        checkInOrder(resize.substr(resize.find("return;}")),
                     {"autoresized=makeViewport(w,h);", "viewport->cleanUp();", "viewport=std::move(resized);",
                      "desc.width=w;desc.height=h;", "rendered=false;"});
        checkInOrder(bodyOf(controller, "RenderTextureController::makeViewport(", "returnmade;"),
                     {"made->init(width,height);", "catch(...){made->cleanUp();throw;}"});

        const std::string viewport = compactSource("graphics/render/RenderTextureViewPort.cpp");
        const size_t cleanUp = viewport.find("voidRenderTextureViewPort::cleanUp(){");
        REQUIRE(cleanUp != std::string::npos);
        checkInOrder(viewport.substr(cleanUp), {"if(initialized)device.getLogicalDevice().waitIdle();",
                                                "cleanupPerRTTResources();"});
    }

    TEST_CASE("VK-1895: a plugin texture's descriptors go after a wait for the GPU")
    {
        const std::string handler = compactSource("graphics/render/RenderPassHandler.cpp");
        checkInOrder(bodyOf(handler, "voidRenderPassHandler::destroyPluginTexture2D(", "RenderPassHandler::registerPluginUITexture("),
                     {"pluginTextureManager->removeUITexture(handle);", "pluginTextureManager->destroyTexture2D(handle);",
                      "unregisterExternalTexture(uiKey);"});
        checkInOrder(bodyOf(handler, "voidRenderPassHandler::unregisterPluginUITexture(", "voidRenderPassHandler::bindWorldMask("),
                     {"pluginTextureManager->removeUITexture(handle);", "if(uiKey.empty())return;",
                      "device.getLogicalDevice().waitIdle();", "unregisterExternalTexture(uiKey);"});

        const std::string manager = compactSource("graphics/render/custom/PluginTextureManager.cpp");
        checkInOrder(bodyOf(manager, "voidPluginTextureManager::destroyTexture2D(", "PluginTextureManager::registerUITexture("),
                     {"device.getLogicalDevice().waitIdle();", "destroyTextureEntry(it->second);"});
    }
}
