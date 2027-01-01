#include "print/Log.hpp"
#include "AsyncFileOperations.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/FileOperationsEvents.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "impl/project/AssetSidecars.hpp"
#include "threading/JobSystem.hpp"
#include <filesystem>

namespace fs = std::filesystem;

namespace
{
    // A command that throws is a failed operation: the job must still end its undo batch and reset `busy`.
    template <typename Command>
    services::FileOperationResult run(const Command& command)
    {
        try
        {
            return events::EventDispatcher::instance().execute(command);
        }
        catch (const std::exception& e)
        {
            services::FileOperationResult failed;
            failed.errorMessage = e.what();
            return failed;
        }
    }

    std::string moveRefusal(const std::vector<std::string>& paths)
    {
        try
        {
            events::fileops::GetMoveRefusalQuery query;
            query.paths = paths;
            return events::EventDispatcher::instance().query(query);
        }
        catch (const std::exception& e)
        {
            return e.what();
        }
    }

    void publishCompleted(const services::FileOperationResult& result)
    {
        events::fileops::FileOpBatchCompletedNotification notification;
        notification.success = result.success;
        notification.errorMessage = result.errorMessage;
        notification.conflicts = result.conflicts;
        events::EventDispatcher::instance().publish(notification);
    }

    services::FileOperationResult copyAll(const std::vector<std::string>& sourcePaths, const std::string& targetFolder)
    {
        auto& dispatcher = events::EventDispatcher::instance();
        const uint32_t total = static_cast<uint32_t>(sourcePaths.size());

        // The undo service keeps a batch opened on a job apart from the main thread's edits.
        if (total > 1)
        {
            events::undoredo::BeginBatchCommand batchCmd;
            batchCmd.description = "Copy " + std::to_string(total) + " items";
            dispatcher.execute(batchCmd);
        }

        services::FileOperationResult result;
        result.success = true;
        for (uint32_t i = 0; i < total; ++i)
        {
            events::fileops::CopyFileCommand cmd;
            cmd.sourcePath = sourcePaths[i];
            cmd.destPath = targetFolder;
            const services::FileOperationResult item = run(cmd);
            if (!item.success)
            {
                result.success = false;
                result.errorMessage += item.errorMessage + "\n";
                result.conflicts.insert(result.conflicts.end(), item.conflicts.begin(), item.conflicts.end());
            }

            events::fileops::FileOpBatchProgressNotification progress;
            progress.currentFile = fs::path(sourcePaths[i]).filename().string();
            progress.completed = i + 1;
            progress.total = total;
            dispatcher.publish(progress);
        }

        if (total > 1)
        {
            dispatcher.execute(events::undoredo::EndBatchCommand{});
        }
        return result;
    }

    // One operation with one undo entry; it publishes the progress itself.
    services::FileOperationResult moveAll(const std::vector<std::string>& sourcePaths, const std::string& targetFolder)
    {
        events::fileops::MoveFilesCommand cmd;
        cmd.sourcePaths = sourcePaths;
        cmd.targetFolder = targetFolder;
        return run(cmd);
    }
}

namespace windows
{
    std::atomic<bool> AsyncFileOperations::busy{false};

    bool AsyncFileOperations::isBusy()
    {
        return busy.load();
    }

    void AsyncFileOperations::executeBatch(std::vector<std::string> sourcePaths, bool isMove,
                                           const std::string& targetFolder, std::function<void()> onComplete)
    {
        if (busy.exchange(true))
        {
            vfLogWarning("File operation already in progress");
            return;
        }

        services::dropSidecarsOfSelectedAssets(sourcePaths);

        auto& dispatcher = events::EventDispatcher::instance();

        events::fileops::FileOpBatchStartedNotification startNotif;
        startNotif.totalOperations = static_cast<uint32_t>(sourcePaths.size());
        startNotif.operationType = isMove ? "Moving" : "Copying";
        dispatcher.publish(startNotif);

        // Here and not on the job: it reads the scene.
        services::FileOperationResult refused;
        refused.errorMessage = isMove ? moveRefusal(sourcePaths) : std::string();
        if (!refused.errorMessage.empty())
        {
            publishCompleted(refused);
            busy.store(false);
            return;
        }

        threading::JobSystem::instance().submit(
            [sourcePaths = std::move(sourcePaths), isMove, targetFolder,
             onComplete = std::move(onComplete)]()
            {
                const services::FileOperationResult result =
                    isMove ? moveAll(sourcePaths, targetFolder) : copyAll(sourcePaths, targetFolder);
                if (result.success && onComplete)
                {
                    onComplete();
                }
                publishCompleted(result);
                busy.store(false);
            },
            threading::JobPriority::LOW
        );
    }

    void AsyncFileOperations::pasteAsync(std::vector<ClipboardItem> items, ClipboardOperation operation,
                                         const std::string& targetFolder, std::function<void()> onCutComplete)
    {
        std::vector<std::string> paths;
        paths.reserve(items.size());
        for (auto& item : items)
        {
            paths.push_back(std::move(item.path));
        }

        bool isMove = (operation == ClipboardOperation::Cut);
        executeBatch(std::move(paths), isMove, targetFolder, isMove ? std::move(onCutComplete) : nullptr);
    }

    void AsyncFileOperations::dropAsync(std::vector<std::string> paths, bool isMove,
                                        const std::string& targetFolder)
    {
        executeBatch(std::move(paths), isMove, targetFolder, nullptr);
    }

    void AsyncFileOperations::deleteAsync(const std::string& path)
    {
        if (busy.exchange(true))
        {
            vfLogWarning("File operation already in progress");
            return;
        }

        auto& dispatcher = events::EventDispatcher::instance();

        events::fileops::FileOpBatchStartedNotification startNotif;
        startNotif.totalOperations = 1;
        startNotif.operationType = "Deleting";
        dispatcher.publish(startNotif);

        threading::JobSystem::instance().submit(
            [path]()
            {
                auto& dispatcher = events::EventDispatcher::instance();

                events::fileops::DeleteFileCommand cmd;
                cmd.path = path;
                auto opResult = run(cmd);

                events::fileops::FileOpBatchProgressNotification progressNotif;
                progressNotif.currentFile = fs::path(path).filename().string();
                progressNotif.completed = 1;
                progressNotif.total = 1;
                dispatcher.publish(progressNotif);

                events::fileops::FileOpBatchCompletedNotification completeNotif;
                completeNotif.success = opResult.success;
                completeNotif.errorMessage = opResult.errorMessage;
                completeNotif.conflicts = opResult.conflicts;
                dispatcher.publish(completeNotif);

                busy.store(false);
            },
            threading::JobPriority::LOW
        );
    }

    void AsyncFileOperations::deleteAsync(const std::vector<std::string>& paths)
    {
        if (paths.empty())
            return;

        if (paths.size() == 1)
        {
            deleteAsync(paths.front());
            return;
        }

        if (busy.exchange(true))
        {
            vfLogWarning("File operation already in progress");
            return;
        }

        auto& dispatcher = events::EventDispatcher::instance();

        events::fileops::FileOpBatchStartedNotification startNotif;
        startNotif.totalOperations = static_cast<uint32_t>(paths.size());
        startNotif.operationType = "Deleting";
        dispatcher.publish(startNotif);

        threading::JobSystem::instance().submit(
            [paths]()
            {
                auto& dispatcher = events::EventDispatcher::instance();

                bool allSucceeded = true;
                std::string errors;
                std::vector<std::string> conflicts;
                const uint32_t total = static_cast<uint32_t>(paths.size());

                events::undoredo::BeginBatchCommand batchCmd;
                batchCmd.description = "Delete " + std::to_string(total) + " items";
                dispatcher.execute(batchCmd);

                for (uint32_t i = 0; i < total; ++i)
                {
                    events::fileops::DeleteFileCommand cmd;
                    cmd.path = paths[i];
                    auto opResult = run(cmd);

                    if (!opResult.success)
                    {
                        allSucceeded = false;
                        errors += opResult.errorMessage + "\n";
                    }
                    conflicts.insert(conflicts.end(), opResult.conflicts.begin(), opResult.conflicts.end());

                    events::fileops::FileOpBatchProgressNotification progressNotif;
                    progressNotif.currentFile = fs::path(paths[i]).filename().string();
                    progressNotif.completed = i + 1;
                    progressNotif.total = total;
                    dispatcher.publish(progressNotif);
                }

                dispatcher.execute(events::undoredo::EndBatchCommand{});

                events::fileops::FileOpBatchCompletedNotification completeNotif;
                completeNotif.success = allSucceeded;
                completeNotif.errorMessage = errors;
                completeNotif.conflicts = conflicts;
                dispatcher.publish(completeNotif);

                busy.store(false);
            },
            threading::JobPriority::LOW
        );
    }
}
