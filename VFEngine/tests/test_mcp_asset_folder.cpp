#include <doctest.h>
#include "tools/McpAssetFolder.hpp"

#include <filesystem>
#include <string>
#include <system_error>

// VK-1721: one root for every MCP path (the project's working directory), and tool-chosen output in the
// project's assets folder, which is that root itself only in launcher-created projects.

namespace fs = std::filesystem;

namespace
{
    // A fresh folder under the temp folder; never a placeholder path on another drive.
    struct TempProject
    {
        fs::path root;

        explicit TempProject(const char* name)
        {
            std::error_code ec;
            root = fs::temp_directory_path(ec) / name;
            fs::remove_all(root, ec);
            fs::create_directories(root, ec);
            root = fs::weakly_canonical(root, ec);
        }

        ~TempProject()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };

    bool sameFolder(const fs::path& a, const fs::path& b)
    {
        std::error_code ec;
        return fs::equivalent(a, b, ec);
    }
}

TEST_SUITE("McpAssetFolder")
{
    TEST_CASE("a launcher-created project: the working directory IS the assets folder")
    {
        TempProject project("vf_mcp_asset_folder_new");
        const fs::path assets = project.root / "assets";
        std::error_code ec;
        fs::create_directories(assets, ec);

        // workingDirectory "assets"; the asset database resolves "assets" to the same folder.
        const fs::path chosen = mcp::tools::chooseMcpAssetFolder(assets, assets);
        CHECK(sameFolder(chosen, assets));
        CHECK(mcp::tools::mcpAssetFolderPrefix(assets, chosen).empty());
    }

    TEST_CASE("an older project (workingDirectory \".\"): its assets subfolder, \"assets\" below the root")
    {
        TempProject project("vf_mcp_asset_folder_old");
        const fs::path assets = project.root / "assets";
        std::error_code ec;
        fs::create_directories(assets, ec);

        const fs::path chosen = mcp::tools::chooseMcpAssetFolder(project.root, assets);
        CHECK(sameFolder(chosen, assets));
        CHECK(mcp::tools::mcpAssetFolderPrefix(project.root, chosen) == "assets");
    }

    TEST_CASE("no usable assets folder: the MCP root")
    {
        TempProject project("vf_mcp_asset_folder_none");

        // Missing on disk.
        CHECK(mcp::tools::chooseMcpAssetFolder(project.root, project.root / "assets") == project.root);
        // No project in the asset database: resolveAssetPath gives a relative "assets".
        CHECK(mcp::tools::chooseMcpAssetFolder(project.root, fs::path("assets")) == project.root);
        CHECK(mcp::tools::chooseMcpAssetFolder(project.root, fs::path()) == project.root);

        // Outside the MCP root (a working directory beside the assets folder): never leave the sandbox.
        TempProject other("vf_mcp_asset_folder_other");
        const fs::path elsewhere = other.root / "assets";
        std::error_code ec;
        fs::create_directories(elsewhere, ec);
        CHECK(mcp::tools::chooseMcpAssetFolder(project.root, elsewhere) == project.root);
        CHECK(mcp::tools::mcpAssetFolderPrefix(project.root, project.root).empty());
    }
}
