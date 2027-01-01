#include "print/Log.hpp"
#include "Pipeline.hpp"
#include "SameOutputCheck.hpp"
#include "../registry/ImporterRegistry.hpp"
#include "../registry/builtin/BuiltinImporters.hpp"
#include "../types/ImportFileScope.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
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

        // The name of the asset that a file becomes, as far as its extension tells. Empty for a model, whose meshes and
        // clips have names of their own, and for dds, ktx and ktx2, whose content decides between .vfImage and .vfHdr.
        // ImportFileScope::commit() checks those.
        std::string plannedOutputName(const std::filesystem::path& source,
                                      const std::vector<import::FormatInfo>& formats)
        {
            std::string extension = source.extension().string();
            if (extension.empty())
                return {};
            extension.erase(0, 1); // the dot
            std::ranges::transform(extension, extension.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (extension == "dds" || extension == "ktx" || extension == "ktx2")
                return {};

            std::string outputExtension;
            for (const import::FormatInfo& format : formats)
            {
                if (std::ranges::find(format.extensions, extension) == format.extensions.end())
                    continue;
                const bool ambiguous = !outputExtension.empty() && outputExtension != format.outputExtension;
                if (ambiguous || format.assetType == resource::AssetType::Mesh)
                    return {};
                outputExtension = format.outputExtension;
            }
            return outputExtension.empty() ? std::string{} : source.stem().string() + "." + outputExtension;
        }

        // One entry per file: why it is not imported, or empty.
        std::vector<std::string> describeRepeatedFiles(const std::vector<importConfig::ImportFiles>& files)
        {
            import::builtin::ensureRegistered();
            const std::vector<import::FormatInfo> formats = import::ImporterRegistry::instance().allFormats();

            std::vector<PlannedOutput> planned;
            planned.reserve(files.size());
            for (const importConfig::ImportFiles& file : files)
            {
                try
                {
                    planned.push_back({file.path, plannedOutputName(file.path, formats)});
                }
                catch (const std::exception&)
                {
                    planned.emplace_back(); // not a valid path: processFile() fails this file alone
                }
            }

            const std::vector<std::optional<RepeatedOutput>> repeated = findRepeatedOutputs(planned);
            std::vector<std::string> errors(files.size());
            for (size_t i = 0; i < files.size(); ++i)
            {
                if (!repeated[i])
                    continue;
                const PlannedOutput& first = planned[repeated[i]->firstFile];
                errors[i] = repeated[i]->sameSource
                    ? "'" + planned[i].sourcePath + "' is in this import twice."
                    : "'" + planned[i].sourcePath + "' was not imported: '" + first.sourcePath +
                      "' comes before it in the list and also becomes '" + first.outputName +
                      "'. Import it again if that one failed. Otherwise rename one of the two or import it into "
                      "another folder.";
            }
            return errors;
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
        threading::CancellationToken::Ptr cancelToken,
        OutputRecorder recordOutputs)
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

        // Two files that become one asset would be written at once and swapped in as they finish, and the .vfmeta would
        // name the other one (VK-1937). So the later file fails: here, or in ImportFileScope::commit() for a model.
        const std::vector<std::string> repeatedFiles = describeRepeatedFiles(files);
        const auto claims = std::make_shared<types::ImportOutputClaims>();

        ImportRun run;
        run.files.reserve(files.size());
        const uint32_t totalFiles = static_cast<uint32_t>(files.size());
        for (uint32_t fileIndex = 0; fileIndex < totalFiles; ++fileIndex)
        {
            queue->tasks.emplace_back(
                [this, file = files[fileIndex], location = std::string(location), fileIndex, totalFiles,
                    progressCallback, cancelToken, claims, recordOutputs, repeatedFile = repeatedFiles[fileIndex]]
                {
                    if (!repeatedFile.empty())
                        return failedOutcome(file.path, repeatedFile);
                    return processFile(file, location, fileIndex, totalFiles, progressCallback, cancelToken, claims,
                                       recordOutputs);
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
                                                  const threading::CancellationToken::Ptr& cancelToken,
                                                  const std::shared_ptr<types::ImportOutputClaims>& claims,
                                                  const OutputRecorder& recordOutputs) const
    {
        // Everything the importer writes on this thread waits in the scope: a file that fails or is cancelled
        // leaves the assets of its last import as they were.
        types::ImportFileScope scope(cancelToken, claims, file.path);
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
            if (recordOutputs)
                recordOutputs(context, scope);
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
