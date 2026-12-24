#include <doctest.h>

#include <cctype>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1898: an open Mesh Preview kept showing the old mesh after a reimport: VK-1867's notification reached the scene,
// physics and the animators, but no preview window. The window needs ImGui and a device, so it is pinned as source.

namespace
{
    namespace fs = std::filesystem;

    // The Mesh Preview window without comments and whitespace.
    std::string previewSource()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "editor" / "windows" / "preview" / "MeshPreviewWindow.cpp";
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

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

TEST_SUITE("MeshPreviewReload")
{
    TEST_CASE("VK-1898: an open mesh preview loads its mesh again after a reimport")
    {
        const std::string code = previewSource();
        checkInOrder(bodyOf(code, "MeshPreviewWindow::MeshPreviewWindow(", "MeshPreviewWindow::~MeshPreviewWindow()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                      "asset::isSameAsset(notification.path,meshPath)", "reloadRequested=true;"});
        CHECK(bodyOf(code, "MeshPreviewWindow::~MeshPreviewWindow()", "voidMeshPreviewWindow::draw()")
                  .find("unsubscribe(assetReloadToken);") != std::string::npos);

        // A load in flight may hold the old file, so the request waits for it instead of being dropped.
        checkInOrder(bodyOf(code, "voidMeshPreviewWindow::draw()", "voidMeshPreviewWindow::initRenderer()"),
                     {"initRenderer();", "if(reloadRequested&&!loadingProgress.isLoading())", "selectedSubMesh=-1;",
                      "selectedLOD=-1;", "startMeshLoad();", "updateAsyncLoading();"});
        checkInOrder(bodyOf(code, "voidMeshPreviewWindow::startMeshLoad()", "voidMeshPreviewWindow::updateAsyncLoading()"),
                     {"reloadRequested=false;", "LoadPreviewMeshAsyncCommand", "loadingProgress.state=services::LoadingState::Pending;"});
    }

    TEST_CASE("VK-1898: the reload keeps the static socket edits that were not saved yet")
    {
        checkInOrder(bodyOf(previewSource(), "voidMeshPreviewWindow::onLoadingComplete()", "voidMeshPreviewWindow::loadSkeletonData()"),
                     {"unsavedSockets=sockets!=savedSockets;", "editedSockets=std::exchange(sockets,{});",
                      "loadSkeletonData();", "savedSockets=sockets;",
                      "if(unsavedSockets&&!hasSkeleton)sockets=std::move(editedSockets);"});
    }
}
