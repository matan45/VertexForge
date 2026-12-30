#include "print/Log.hpp"
#include "Import.hpp"
#include "threading/JobSystem.hpp"
#include "asset/AssetGUID.hpp"
#include "asset/AssetMetadata.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include <filesystem>
#include <future>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#include "../pipeline/stages/FileValidationStage.hpp"
#include "../pipeline/stages/HeaderReadingStage.hpp"
#include "../pipeline/stages/FileTypeDetectionStage.hpp"
#include "../pipeline/stages/FileProcessingStage.hpp"
#include "../registry/ImporterRegistry.hpp"
#include "../registry/builtin/BuiltinImporters.hpp"
#include "../types/ImportFileScope.hpp"
#include "../types/MeshFracturer.hpp"

namespace controllers
{
    namespace
    {
        std::mutex cancelTokensMutex;
        std::vector<std::weak_ptr<threading::CancellationToken>> cancelTokens;

        std::string deriveOutputPath(const pipeline::ImportContext& ctx)
        {
            auto& registry = import::ImporterRegistry::instance();

            if (auto* importer = registry.importerFor(ctx.fileType))
            {
                std::string fileName = importer->deriveOutputFile(ctx);
                if (!fileName.empty())
                    return (std::filesystem::path(ctx.location) / fileName).string();
            }

            auto info = registry.formatInfo(ctx.fileType);
            if (!info || info->outputExtension.empty()) return {};

            return (std::filesystem::path(ctx.location) / (ctx.fileName + "." + info->outputExtension)).string();
        }

        resource::AssetType fileTypeToAssetType(const std::string& ft)
        {
            auto info = import::ImporterRegistry::instance().formatInfo(ft);
            return info ? info->assetType : resource::AssetType::COUNT;
        }

        resource::AssetType assetTypeForContext(const pipeline::ImportContext& ctx)
        {
            if (auto* importer = import::ImporterRegistry::instance().importerFor(ctx.fileType))
            {
                auto overridden = importer->deriveAssetType(ctx);
                if (overridden != resource::AssetType::COUNT)
                    return overridden;
            }
            return fileTypeToAssetType(ctx.fileType);
        }

        // Writes the sidecar for a freshly imported asset, or refreshes an existing
        // one in place (VK-1629: a reimport must update the source path, timestamp
        // and chosen options while the GUID and everything scanned into the sidecar
        // afterwards — dependencies, fracture data — survive untouched).
        // False: the sidecar is the one from before, or there is none.
        bool createVfMeta(const std::string& outputPath, const std::string& sourcePath,
                          resource::AssetType assetType, const importConfig::ImportConfig& config)
        {
            const auto lock = types::lockImportOutputs(); // another import may be giving this file new fracture data
            auto metaPath = asset::AssetMetadataSerializer::getMetaPath(outputPath);
            const auto existing = asset::AssetMetadataSerializer::load(metaPath);
            if (!existing && !asset::AssetMetadataSerializer::mayCreate(metaPath))
                return false;

            asset::AssetMetadata metadata = existing.value_or(asset::AssetMetadata{});
            if (!existing)
                metadata.guid = asset::AssetDatabase::instance().guidForNewMeta(outputPath);
            metadata.type = assetType;
            metadata.importSourcePath = sourcePath;
            metadata.formatVersion = asset::AssetMetadata::kCurrentFormatVersion;
            metadata.importOptions = config.customOptions;

            auto now = std::chrono::system_clock::now();
            auto time = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &time);
#else
            localtime_r(&time, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
            metadata.importTimestamp = buf;

            return asset::AssetMetadataSerializer::save(metadata, metaPath);
        }

        // `errors` gets what went wrong after an asset was written; its result stays a success.
        std::vector<ImportFileResult> handleFileSuccess(const pipeline::ImportContext& ctx,
                                                        std::vector<std::string>& errors)
        {
            vfLogInfo("Successfully processed: {}", ctx.file.path);

            const resource::AssetType assetType = assetTypeForContext(ctx);

            std::vector<ImportFileResult> results;

            auto addResult = [&](const std::string& outputPath, resource::AssetType outputType)
            {
                ImportFileResult fileResult;
                fileResult.success = true;
                fileResult.fileName = outputPath.empty()
                                          ? ctx.fileName
                                          : std::filesystem::path(outputPath).stem().string();
                fileResult.sourcePath = ctx.file.path;
                fileResult.outputPath = outputPath;
                fileResult.fileType = ctx.fileType;

                // A single import can emit mixed asset types (e.g. .vfMesh outputs
                // plus extracted .vfImage textures); a per-output type overrides
                // the context default.
                const resource::AssetType resolvedType =
                    (outputType != resource::AssetType::COUNT) ? outputType : assetType;
                fileResult.assetType = resolvedType;

                // Create or refresh the .vfmeta sidecar (importSource, timestamp,
                // import options).
                if (!outputPath.empty() && resolvedType != resource::AssetType::COUNT &&
                    !createVfMeta(outputPath, ctx.file.path, resolvedType, ctx.file.config))
                {
                    errors.push_back("'" + outputPath + "' was imported, but its .vfmeta could not be written, so a "
                                     "Reimport does not know these settings. Is the .vfmeta read-only, damaged or "
                                     "open in another program?");
                }

                results.push_back(std::move(fileResult));
            };

            if (!ctx.outputFiles.empty())
            {
                // One input file emitted multiple engine assets (e.g. one
                // .vfMesh per mesh in the model): a .vfmeta and a result each.
                for (const auto& output : ctx.outputFiles)
                    addResult(output.path, output.type);
            }
            else
            {
                // The default output path is a prediction.
                const std::string outputPath = deriveOutputPath(ctx);
                if (!outputPath.empty() && !std::filesystem::exists(outputPath))
                    throw std::runtime_error("the importer did not write '" + outputPath + "'");
                addResult(outputPath, resource::AssetType::COUNT);
            }
            return results;
        }

        // Every error is one failed result, beside the outputs that were written.
        void addFailures(ImportResult& result, const std::string& sourcePath, const std::vector<std::string>& errors)
        {
            for (const std::string& error : errors)
            {
                ImportFileResult fileResult;
                fileResult.sourcePath = sourcePath;
                fileResult.errorMessage = error;
                result.fileResults.push_back(std::move(fileResult));
            }
            result.failureCount += errors.size();
        }

        void addCancelled(ImportResult& result, const std::string& sourcePath)
        {
            ImportFileResult fileResult;
            fileResult.sourcePath = sourcePath;
            fileResult.errorMessage = std::string(kImportCancelled);
            fileResult.cancelled = true;
            result.fileResults.push_back(std::move(fileResult));
            ++result.cancelledCount;
        }

        // Tracks a whole synchronous run so waitForIdle() can drain in-flight imports before importers are
        // unregistered.
        class ActiveImportScope
        {
        public:
            explicit ActiveImportScope(std::atomic<uint32_t>& activeImports) : counter(activeImports)
            {
                counter.fetch_add(1);
            }
            ~ActiveImportScope() { counter.fetch_sub(1); }
            ActiveImportScope(const ActiveImportScope&) = delete;
            ActiveImportScope& operator=(const ActiveImportScope&) = delete;

        private:
            std::atomic<uint32_t>& counter;
        };
    }

    ImportResult Import::importFiles(const std::vector<importConfig::ImportFiles>& paths,
                                     ImportProgressCallback progressCallback)
    {
        return importFilesInto(paths, location, std::move(progressCallback));
    }

    ImportResult Import::importFilesInto(const std::vector<importConfig::ImportFiles>& paths,
                                         std::string_view targetLocation,
                                         ImportProgressCallback progressCallback,
                                         threading::CancellationToken::Ptr cancelToken)
    {
        ImportResult result;
        if (paths.empty()) return result;

        if (!cancelToken)
            cancelToken = createCancelToken();

        if (!importPipeline)
        {
            initialize();
        }

        const ActiveImportScope activeScope(activeImports);

        vfLogInfo("Starting import of {} files", paths.size());

        // Own a copy: targetLocation may alias the static `location`, which the UI
        // thread can reassign while the pipeline is still running.
        const std::string targetCopy(targetLocation);
        result = waitForCompletion(importPipeline->processFiles(paths, targetCopy, progressCallback, cancelToken),
                                   progressCallback, paths);

        vfLogInfo("Import process completed");
        return result;
    }

    ImportResult Import::fractureMesh(const std::string& meshPath,
                                      const std::map<std::string, importConfig::ImportOptionValue>& options,
                                      ImportProgressCallback progressCallback,
                                      threading::CancellationToken::Ptr cancelToken)
    {
        if (!cancelToken)
            cancelToken = createCancelToken();

        if (!importPipeline)
        {
            initialize(); // the LOD generator uses the JobSystem
        }

        const ActiveImportScope activeScope(activeImports);
        vfLogInfo("Fracturing mesh {}", meshPath);

        const std::string meshName = std::filesystem::path(meshPath).filename().string();
        const auto report = [&progressCallback, &meshName](float progress)
        {
            if (progressCallback)
                progressCallback(meshName, 1, 1, progress);
        };

        ImportResult result;
        try
        {
            types::ImportFileScope scope(cancelToken);
            const std::filesystem::path outputPath = types::fractureMeshFile(meshPath, options, report);
            types::throwIfImportCancelled();
            const std::vector<std::string> errors = scope.commit();
            if (!scope.failed(outputPath))
            {
                ImportFileResult fileResult;
                fileResult.success = true;
                fileResult.sourcePath = meshPath;
                fileResult.fileName = outputPath.stem().string();
                fileResult.outputPath = outputPath.string();
                fileResult.assetType = resource::AssetType::Mesh;
                result.fileResults.push_back(std::move(fileResult));
                ++result.successCount;
            }
            for (const std::string& error : errors)
                vfLogError("Fracture of {}: {}", meshPath, error);
            addFailures(result, meshPath, errors);
        }
        catch (const types::ImportCancelled&)
        {
            addCancelled(result, meshPath);
        }
        catch (const std::exception& e)
        {
            vfLogError("Fracture of {} failed: {}", meshPath, e.what());
            addFailures(result, meshPath, {e.what()});
        }
        report(1.0f);
        return result;
    }

    void Import::setLocation(std::string_view newLocation)
    {
        location = newLocation;
    }

    std::string Import::getLocation()
    {
        return location;
    }

    void Import::initialize()
    {
        // The process-wide JobSystem (Threading.dll). A host has started it already; Tests.exe may not have.
        threading::JobSystem::instance().init();
        import::builtin::ensureRegistered();
        setupPipeline();
    }

    void Import::shutdown()
    {
        // Plugin-owned importers must go before plugin DLLs unload — drain any
        // running import first so no worker is inside a plugin vtable.
        waitForIdle();
        import::ImporterRegistry::instance().unregisterAllExceptOwner("engine");

        importPipeline.reset();
        threading::JobSystem::instance().shutdown();
    }

    void Import::addCustomStage(std::unique_ptr<pipeline::PipelineStage> stage)
    {
        if (!importPipeline)
        {
            initialize();
        }

        vfLogInfo("Adding custom import pipeline stage: {}", stage->getName());
        importPipeline->addStage(std::move(stage));
    }

    threading::CancellationToken::Ptr Import::createCancelToken()
    {
        auto token = threading::CancellationToken::create();
        const std::lock_guard lock(cancelTokensMutex);
        std::erase_if(cancelTokens, [](const auto& old) { return old.expired(); });
        cancelTokens.push_back(token);
        return token;
    }

    void Import::requestCancel()
    {
        size_t cancelled = 0;
        {
            const std::lock_guard lock(cancelTokensMutex);
            for (const auto& entry : cancelTokens)
            {
                const auto token = entry.lock();
                if (!token || token->isCancelled())
                    continue;
                token->cancel();
                ++cancelled;
            }
        }
        if (cancelled > 0)
            vfLogInfo("Import cancellation requested");
    }

    std::vector<import::FormatInfo> Import::supportedFormats()
    {
        import::builtin::ensureRegistered();
        return import::ImporterRegistry::instance().allFormats();
    }

    resource::AssetType Import::assetTypeFor(const std::string& fileType)
    {
        import::builtin::ensureRegistered();
        return fileTypeToAssetType(fileType);
    }

    std::vector<import::ImportOptionDesc> Import::optionsForExtension(const std::string& extension)
    {
        import::builtin::ensureRegistered();
        return import::ImporterRegistry::instance().optionsForExtension(extension);
    }

    void Import::registerImporter(std::unique_ptr<import::AssetImporter> importer,
                                  std::string_view ownerTag)
    {
        import::builtin::ensureRegistered();
        import::ImporterRegistry::instance().registerImporter(std::move(importer), ownerTag);
    }

    void Import::unregisterImportersByOwner(std::string_view ownerTag)
    {
        waitForIdle();
        import::ImporterRegistry::instance().unregisterByOwner(ownerTag);
    }

    void Import::waitForIdle()
    {
        while (activeImports.load() != 0)
        {
            requestCancel(); // each time: another import may have started meanwhile
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    bool Import::isImporting()
    {
        return activeImports.load() != 0;
    }

    void Import::setupPipeline()
    {
        importPipeline = std::make_unique<pipeline::ImportPipeline>();

        importPipeline->addStage(std::make_unique<pipeline::stages::FileValidationStage>());
        importPipeline->addStage(std::make_unique<pipeline::stages::HeaderReadingStage>());
        importPipeline->addStage(std::make_unique<pipeline::stages::FileTypeDetectionStage>());
        importPipeline->addStage(std::make_unique<pipeline::stages::FileProcessingStage>());

    }

    ImportResult Import::waitForCompletion(pipeline::ImportRun run,
                                           ImportProgressCallback progressCallback,
                                           const std::vector<importConfig::ImportFiles>& originalPaths)
    {
        ImportResult result;
        const uint32_t totalFiles = static_cast<uint32_t>(run.files.size());

        for (size_t i = 0; i < run.files.size(); ++i)
        {
            const std::string& sourcePath = originalPaths[i].path;
            const pipeline::ImportFileOutcome outcome = run.files[i].get();

            if (outcome.cancelled)
                addCancelled(result, sourcePath);
            addFailures(result, sourcePath, outcome.errors);

            // A file whose only output could not be replaced has nothing left to report as written.
            if (outcome.context && (outcome.errors.empty() || !outcome.context->outputFiles.empty()))
            {
                try
                {
                    // A single input file may yield several output assets
                    // (one .vfMesh per mesh), so success produces N results.
                    std::vector<std::string> errors;
                    auto successResults = handleFileSuccess(*outcome.context, errors);
                    result.successCount += successResults.size();
                    std::ranges::move(successResults, std::back_inserter(result.fileResults));
                    addFailures(result, sourcePath, errors);
                }
                catch (const std::exception& e)
                {
                    vfLogError("Import of {} failed: {}", sourcePath, e.what());
                    addFailures(result, sourcePath, {e.what()});
                }
            }

            if (progressCallback)
                progressCallback(sourcePath, static_cast<uint32_t>(i + 1), totalFiles, 1.0f);
        }

        vfLogInfo("Import completed: {} successful, {} failed, {} cancelled", result.successCount,
                  result.failureCount, result.cancelledCount);
        return result;
    }
}
