#pragma once
#include "../EventTypes.hpp"
#include "../../data/FileOperationsTypes.hpp"
#include "asset/PathMove.hpp"
#include <string>
#include <vector>

namespace events::fileops {

    struct MoveFileCommand : ICommand<services::FileOperationResult> {
        std::string sourcePath;
        std::string destPath;

        std::string_view getName() const override { return "MoveFile"; }
    };

    // VK-1970: moves files and folders into a folder as one operation: one undo entry, one pass over the references.
    // An item that cannot move is reported, the others go on. Ask GetMoveRefusalQuery first.
    struct MoveFilesCommand : ICommand<services::FileOperationResult> {
        std::vector<std::string> sourcePaths;
        std::string targetFolder;

        std::string_view getName() const override { return "MoveFiles"; }
    };

    struct CopyFileCommand : ICommand<services::FileOperationResult> {
        std::string sourcePath;
        std::string destPath;

        std::string_view getName() const override { return "CopyFile"; }
    };

    struct DeleteFileCommand : ICommand<services::FileOperationResult> {
        std::string path;

        std::string_view getName() const override { return "DeleteFile"; }
    };

    // ============================================
    // QUERIES
    // ============================================

    // Why these files cannot be moved or renamed now; empty when they can. Main thread only: it reads the scene.
    struct GetMoveRefusalQuery : IQuery<std::string> {
        std::vector<std::string> paths;

        std::string_view getName() const override { return "GetMoveRefusal"; }
    };

    // The editor moves, copies or deletes files in the background, or what is loaded does not follow a move yet. Play
    // cannot start then: Stop would bring the old paths back.
    struct IsFileOperationPendingQuery : IQuery<bool> {
        std::string_view getName() const override { return "IsFileOperationPending"; }
    };

    // ============================================
    // NOTIFICATIONS - Broadcast state changes
    // ============================================

    // One operation, its undo or its redo; the files are at their new place. May come from a worker thread. The asset
    // files still have the old paths: ReferencesUpdatedNotification follows.
    struct FilesMovedNotification : INotification {
        std::vector<asset::PathMove> moves; // files and whole folders, in the order they moved

        std::string_view getName() const override { return "FilesMoved"; }
    };

    // Once for each FilesMovedNotification, seconds later in a large project, also when no file named what moved.
    struct ReferencesUpdatedNotification : INotification {
        std::vector<asset::PathMove> moves;
        std::vector<std::string> files; // asset files that got the new paths

        std::string_view getName() const override { return "ReferencesUpdated"; }
    };

    struct FileDeletedNotification : INotification {
        std::string path;

        std::string_view getName() const override { return "FileDeleted"; }
    };

    // VK-1930: a file or a whole folder appeared together with its .vfmeta files: a copy, its redo, or a deleted
    // folder that an undo brought back. May come from a worker thread.
    struct FileAddedNotification : INotification {
        std::string path;

        std::string_view getName() const override { return "FileAdded"; }
    };

    struct FolderCreatedNotification : INotification {
        std::string path;

        std::string_view getName() const override { return "FolderCreated"; }
    };

    // ============================================
    // BATCH OPERATION NOTIFICATIONS - Async progress
    // ============================================

    struct FileOpBatchStartedNotification : INotification {
        uint32_t totalOperations = 0;
        std::string operationType; // "Moving", "Copying", "Deleting"

        std::string_view getName() const override { return "FileOpBatchStarted"; }
    };

    struct FileOpBatchProgressNotification : INotification {
        std::string currentFile;
        uint32_t completed = 0;
        uint32_t total = 0;

        std::string_view getName() const override { return "FileOpBatchProgress"; }
    };

    struct FileOpBatchCompletedNotification : INotification {
        bool success = true;
        std::string errorMessage;
        std::vector<std::string> conflicts;

        std::string_view getName() const override { return "FileOpBatchCompleted"; }
    };

}
