#pragma once

#include "PathSandbox.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

// VK-1721: where MCP tools put the files they name themselves. Header-only so the Tests project pins it
// (test_mcp_asset_folder.cpp).
//
// Every agent path is relative to ONE root, the MCP root = ProjectConfig::workingDirectory (the content
// browser root; terrainProjectRoot()). The engine keeps assets in the project's assets folder,
// AssetDatabase::resolveAssetPath("assets") (EQS templates in assets/eqs, volumetric bakes in
// assets/volnav, AssetRef "assets/..." paths). In a project the launcher created the two are the same
// folder (workingDirectory "assets"); in an older project whose workingDirectory is the project folder
// itself ("."), the assets folder is its "assets" subfolder, and a default chosen relative to the MCP
// root (navmesh/<scene>, terrains/, a new material) landed beside it instead of in it.
namespace mcp::tools
{
    // The folder for tool-chosen output: `engineAssetsFolder` when it is an absolute, existing folder
    // inside `mcpRoot` (the root itself included), else `mcpRoot`. The result lies inside the sandbox.
    inline std::filesystem::path chooseMcpAssetFolder(const std::filesystem::path& mcpRoot,
                                                      const std::filesystem::path& engineAssetsFolder)
    {
        namespace fs = std::filesystem;
        if (engineAssetsFolder.empty() || !engineAssetsFolder.is_absolute())
            return mcpRoot; // no project in the asset database: "assets" would be relative to the cwd

        std::error_code ec;
        if (!fs::is_directory(engineAssetsFolder, ec))
            return mcpRoot;

        std::string error;
        const auto inside = resolveInside(mcpRoot, pathToUtf8(engineAssetsFolder), error);
        return inside.has_value() ? *inside : mcpRoot;
    }

    // The asset folder relative to the MCP root, with '/' separators: "" when it IS the MCP root (the
    // prefix an agent puts before "ai/<Name>.vfBehaviorTree" and the like).
    inline std::string mcpAssetFolderPrefix(const std::filesystem::path& mcpRoot,
                                            const std::filesystem::path& assetFolder)
    {
        // launch::relativeInside: canonical and case-insensitive, "." for the root itself.
        const std::optional<std::filesystem::path> relative = launch::relativeInside(mcpRoot, assetFolder);
        if (!relative.has_value() || *relative == ".")
            return {};
        return genericPathToUtf8(*relative);
    }
}
