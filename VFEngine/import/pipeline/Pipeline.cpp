#include "print/Log.hpp"
#include "Pipeline.hpp"
#include "../types/ImportFileScope.hpp"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <utility>

namespace pipeline
{
    namespace
    {
        // As many as the decoders let through at once (ImportDecodeLock and its twins).
        constexpr size_t maxFilesAtOnce = 2;

        ImportFileOutcome failedOutcome(const std::string& path, std::string error)
        {
            vfLogError("Import of {} failed: {}", path, error);
            ImportFileOutcome outcome;
            outcome.errors.push_back(std::move(error));
            return outcome;
        }
    }

    void ImportPipeline::addStage(std::unique_ptr<PipelineStage> stage)
    {
        stages.push_back(std::move(stage));
    }

    ImportRun ImportPipeline::processFiles(
        const std::vector<importConfig::ImportFiles>& files,
        std::string_view location,
        controllers::ImportProgressCallback progressCallback,
        threading::CancellationToken::Ptr cancelToken)
    {
        // Threads of its own, not the JobSystem: a file waits for the LOD jobs it submits, and with a file on
        // every worker nobody was left to run them. A file also takes seconds, which starved the frame's jobs.
        struct Queue
        {
            std::vector<std::packaged_task<ImportFileOutcome()>> tasks;
            std::atomic<size_t> next{0};
        };
        const auto queue = std::make_shared<Queue>();
        queue->tasks.reserve(files.size());

        ImportRun run;
        run.files.reserve(files.size());
        const uint32_t totalFiles = static_cast<uint32_t>(files.size());
        for (uint32_t fileIndex = 0; fileIndex < totalFiles; ++fileIndex)
        {
            queue->tasks.emplace_back(
                [this, file = files[fileIndex], location = std::string(location), fileIndex, totalFiles,
                    progressCallback, cancelToken]
                {
                    return processFile(file, location, fileIndex, totalFiles, progressCallback, cancelToken);
                });
            run.files.push_back(queue->tasks.back().get_future());
        }

        const size_t threadCount = std::min(files.size(), maxFilesAtOnce);
        run.threads.reserve(threadCount);
        for (size_t i = 0; i < threadCount; ++i)
        {
            run.threads.emplace_back([queue]
            {
                for (size_t next = queue->next++; next < queue->tasks.size(); next = queue->next++)
                    queue->tasks[next]();
            });
        }
        return run;
    }

    ImportFileOutcome ImportPipeline::processFile(const importConfig::ImportFiles& file,
                                                  std::string_view location,
                                                  uint32_t fileIndex,
                                                  uint32_t totalFiles,
                                                  const controllers::ImportProgressCallback& progressCallback,
                                                  const threading::CancellationToken::Ptr& cancelToken) const
    {
        // Everything the importer writes on this thread waits in the scope: a file that fails or is cancelled
        // leaves the assets of its last import as they were.
        types::ImportFileScope scope(cancelToken);
        try
        {
            types::throwIfImportCancelled();

            ImportContext context(file, location);
            context.fileIndex = fileIndex;
            context.totalFiles = totalFiles;
            context.progressCallback = progressCallback;
            context.writeOutput = [](const std::string& path, std::string_view bytes)
            {
                resource::AtomicFileWriter writer = types::openOutput(path);
                writer.stream().write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                types::finishOutput(std::move(writer));
            };

            // Report initial progress for this file
            if (progressCallback)
            {
                progressCallback(file.path, fileIndex + 1, totalFiles, 0.0f);
            }

            for (const auto& stage : stages)
            {
                types::throwIfImportCancelled();
                vfLogDebug("Processing file {} through stage: {}", file.path, stage->getName());

                auto result = stage->process(std::move(context));
                if (!result.has_value())
                    return failedOutcome(file.path, "stage '" + stage->getName() + "' failed");

                context = std::move(result.value());
                if (!context.isValid)
                    return failedOutcome(file.path, context.errorMessage);
            }

            // No check here: the importer is done, and one that writes its files itself has already replaced them.
            ImportFileOutcome outcome;
            outcome.errors = scope.commit();
            for (const std::string& error : outcome.errors)
                vfLogError("Import of {}: {}", file.path, error);

            std::erase_if(context.outputFiles, [&](const ImportContext::OutputAsset& output)
            {
                if (scope.failed(output.path))
                    return true; // commit() said why

                std::error_code ec;
                if (std::filesystem::exists(output.path, ec))
                    return false;

                outcome.errors.push_back("the importer did not write '" + output.path + "'");
                vfLogError("Import of {}: {}", file.path, outcome.errors.back());
                return true;
            });
            outcome.context = std::move(context);

            vfLogDebug("Successfully processed file: {}", file.path);
            return outcome;
        }
        catch (const types::ImportCancelled&)
        {
            vfLogInfo("Import of {} was cancelled", file.path);
            ImportFileOutcome outcome;
            outcome.cancelled = true;
            return outcome;
        }
        catch (const std::exception& e)
        {
            return failedOutcome(file.path, e.what());
        }
    }
}
