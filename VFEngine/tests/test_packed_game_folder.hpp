#pragma once

// VK-1842: a temporary game folder whose .vfpak holds the given entries, made the working directory with the
// VirtualFileSystem in archive mode while the guard lives, as a shipped Runtime.exe runs beside its .vfpak
// (VirtualFileSystem::initialize looks for a .vfpak only in the working directory). The destructor shuts the
// VirtualFileSystem down, restores the working directory and deletes the folder. Resolve repo files
// (repo_scan::findRepoRoot falls back to the working directory) outside the guard's scope.

#include <archive/VFPakFormat.hpp>
#include <archive/VFPakWriter.hpp>
#include <resource/VirtualFileSystem.hpp>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace packed_game
{
    struct PackedEntry
    {
        std::string key;     // the archive key: relative, '/'-separated, e.g. "Assets/Meshes/rock.vfMesh.vfmeta"
        std::string content; // the entry's bytes
    };

    class PackedGameFolder
    {
    public:
        // `name` is the folder created in the temp folder (an old one is replaced).
        PackedGameFolder(const std::wstring& name, const std::vector<PackedEntry>& entries)
            : folder(std::filesystem::temp_directory_path() / name)
        {
            std::error_code ec;
            std::filesystem::remove_all(folder, ec);
            std::filesystem::create_directories(folder);

            const std::filesystem::path pakPath = folder / "Game.vfpak";
            bool written = false;
            {
                // LZ4, as the exporter packs a .vfmeta (GameExporter::packAssets).
                archive::VFPakWriter writer;
                written = writer.create(pakPath);
                for (const PackedEntry& entry : entries)
                {
                    written = written && writer.addMemory(entry.key, entry.content.data(), entry.content.size(),
                                                          archive::CompressionType::LZ4);
                }
                written = written && writer.finalize();
            }
            if (!written)
            {
                std::filesystem::remove_all(folder, ec);
                throw std::runtime_error("PackedGameFolder: could not write " + pakPath.string());
            }

            previousWorkingDirectory = std::filesystem::current_path();
            std::filesystem::current_path(folder);
            resource::VirtualFileSystem::instance().initialize();
        }

        ~PackedGameFolder()
        {
            resource::VirtualFileSystem::instance().shutdown();
            std::error_code ec;
            std::filesystem::current_path(previousWorkingDirectory, ec);
            std::filesystem::remove_all(folder, ec);
        }

        PackedGameFolder(const PackedGameFolder&) = delete;
        PackedGameFolder& operator=(const PackedGameFolder&) = delete;

    private:
        std::filesystem::path folder;
        std::filesystem::path previousWorkingDirectory;
    };
}
