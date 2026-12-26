#pragma once
#include "Import.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "print/Log.hpp"
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace windows
{
    // VK-1892: runs the editor's own imports (import dialog, Reimport). An import works on a thread of its own
    // and publishes its progress from there, but its result waits for publishCompleted(), so whatever reacts to
    // a finished import runs on the main thread between two frames. Main thread only.
    class ImportJobRunner
    {
    public:
        using ImportFn = std::function<controllers::ImportResult(
            const std::vector<importConfig::ImportFiles>& files, std::string_view destination,
            controllers::ImportProgressCallback progressCallback, threading::CancellationToken::Ptr cancelToken)>;

        explicit ImportJobRunner(ImportFn importFunction = &controllers::Import::importFilesInto)
            : importFn(std::move(importFunction))
        {
        }

        ~ImportJobRunner() { shutdown(); }

        ImportJobRunner(const ImportJobRunner&) = delete;
        ImportJobRunner& operator=(const ImportJobRunner&) = delete;

        static ImportJobRunner& instance()
        {
            static ImportJobRunner runner;
            return runner;
        }

        // Returns at once. False when there is nothing to import or shutdown() was called.
        bool start(std::vector<importConfig::ImportFiles> files, std::string destination)
        {
            if (stopped || files.empty())
                return false;

            events::resource::ImportStartedNotification started;
            for (const auto& file : files)
                started.files.push_back(file.path);
            events::EventDispatcher::instance().publish(started);

            // Made here, not on the thread: a cancel that comes before the thread runs must stop it too.
            const auto cancelToken = controllers::Import::createCancelToken();

            std::packaged_task<events::resource::ImportCompletedNotification()> task(
                [importFn = importFn, files = std::move(files), destination = std::move(destination), cancelToken]()
                {
                    return run(importFn, files, destination, cancelToken);
                });

            // Not std::async: the JobSystem gives the importing thread one of its few external slots until that
            // thread ends, and a pooled thread outlives the import (and the JobSystem).
            Job job;
            job.cancelToken = cancelToken;
            job.result = task.get_future();
            job.thread = std::thread(std::move(task));
            jobs.push_back(std::move(job));
            return true;
        }

        // Announces the imports that finished since the last call.
        void publishCompleted()
        {
            // Taken out of `jobs` first: a subscriber may start the next import.
            std::vector<events::resource::ImportCompletedNotification> completed;
            for (auto job = jobs.begin(); job != jobs.end();)
            {
                if (job->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                {
                    ++job;
                    continue;
                }
                job->thread.join();
                completed.push_back(job->result.get());
                job = jobs.erase(job);
            }

            for (const auto& notification : completed)
                events::EventDispatcher::instance().publish(notification);
        }

        // True until the last import was announced.
        bool isBusy() const { return !jobs.empty(); }

        // Cancels this runner's imports, waits for them and announces nothing: the windows and services that
        // listen are about to go. The importer already wrote the .vfmeta files, so the next project load finds
        // the new assets.
        void shutdown()
        {
            stopped = true;
            if (jobs.empty())
                return;

            for (Job& job : jobs)
                job.cancelToken->cancel();
            for (Job& job : jobs)
                job.thread.join();
            jobs.clear();
        }

    private:
        struct Job
        {
            threading::CancellationToken::Ptr cancelToken;
            std::thread thread;
            std::future<events::resource::ImportCompletedNotification> result;
        };

        // On the import thread. Never throws an import's error: every import that started must complete.
        static events::resource::ImportCompletedNotification run(const ImportFn& importFn,
                                                                 const std::vector<importConfig::ImportFiles>& files,
                                                                 const std::string& destination,
                                                                 const threading::CancellationToken::Ptr& cancelToken)
        {
            // The importer also calls this from the threads that import the files.
            const auto progressCallback = [](std::string_view currentFile, uint32_t /*fileIndex*/,
                                             uint32_t /*totalFiles*/, float fileProgress)
            {
                events::resource::ImportProgressNotification progress;
                progress.currentFile = std::string(currentFile);
                progress.progress = fileProgress;
                events::EventDispatcher::instance().publish(progress);
            };

            controllers::ImportResult result;
            try
            {
                result = importFn(files, destination, progressCallback, cancelToken);
            }
            catch (const std::exception& e)
            {
                result = failedResult(files, e.what());
            }
            catch (...)
            {
                result = failedResult(files, "Unknown error");
            }

            vfLogInfo("Imported {} into {} ({} succeeded, {} failed, {} cancelled)",
                      files.size() == 1 ? files.front().path : std::to_string(files.size()) + " files",
                      destination, result.successCount, result.failureCount, result.cancelledCount);

            events::resource::ImportCompletedNotification completed;
            completed.results.reserve(result.fileResults.size());
            for (const auto& fileResult : result.fileResults)
            {
                // Here, not in the importer: what Import.dll logs never reaches the Console, and the progress
                // window sends the user there.
                if (!fileResult.success && !fileResult.cancelled)
                    vfLogError("Import of {} failed: {}", fileResult.sourcePath, fileResult.errorMessage);

                services::ImportResult res;
                res.sourcePath = fileResult.sourcePath;
                res.outputPath = fileResult.outputPath;
                res.assetType = fileResult.assetType;
                res.success = fileResult.success;
                res.errorMessage = fileResult.errorMessage;
                completed.results.push_back(std::move(res));
            }
            return completed;
        }

        static controllers::ImportResult failedResult(const std::vector<importConfig::ImportFiles>& files,
                                                      const std::string& error)
        {
            controllers::ImportResult result;
            result.failureCount = files.size();
            for (const auto& file : files)
            {
                controllers::ImportFileResult fileResult;
                fileResult.sourcePath = file.path;
                fileResult.errorMessage = error;
                result.fileResults.push_back(std::move(fileResult));
            }
            return result;
        }

        ImportFn importFn;
        std::vector<Job> jobs;
        bool stopped = false;
    };
}
