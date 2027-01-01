#pragma once
#include "../../interfaces/project/IFileOperationsService.hpp"
#include "../../interfaces/editor/IUndoRedoService.hpp"
#include "../../events/project/FileOperationsEvents.hpp"
#include "asset/PathMove.hpp"
#include <memory>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace services
{
    class FileOperationsServiceImpl : public IFileOperationsService
    {
    private:
        std::shared_ptr<IUndoRedoService> undoRedoService;
        std::filesystem::path trashFolder;  // For storing deleted files for undo

    public:
        // An empty trashFolder means VertexForge_Trash in the temp folder.
        explicit FileOperationsServiceImpl(std::shared_ptr<IUndoRedoService> undoRedoService,
                                           std::filesystem::path trashFolder = {});
        ~FileOperationsServiceImpl() override = default;

        void registerEventHandlers() override;

        // File Operations
        FileOperationResult moveFile(const std::string& sourcePath, const std::string& destPath) override;
        FileOperationResult moveFiles(const std::vector<std::string>& sourcePaths,
                                      const std::string& targetFolder) override;
        FileOperationResult copyFile(const std::string& sourcePath, const std::string& destPath) override;
        FileOperationResult deleteFile(const std::string& path) override;

    private:
        std::string getProjectRoot() const;
        // The path below the project's own spelling of its folder, when it leads there another way (a junction, a
        // mapped drive). The asset database compares the text of paths.
        std::string inProjectSpelling(const std::string& path) const;
        // Moves one file or folder with its sidecars. Nothing when it cannot; `result` says why.
        std::optional<asset::PathMove> moveOne(const std::string& sourcePath, const std::string& destPath,
                                               FileOperationResult& result) const;
        // What follows the renames, once for all of them.
        void completeMoves(std::vector<asset::PathMove> moves, FileOperationResult& result) const;
        bool ensureTrashFolder();
        std::string generateTrashPath(const std::string& originalPath);
        bool isSubPath(const std::filesystem::path& path, const std::filesystem::path& base) const;
    };
}
