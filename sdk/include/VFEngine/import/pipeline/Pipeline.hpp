#pragma once
#include <vector>
#include <memory>
#include <future>
#include <optional>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include "config/Config.hpp"
#include "resource/AssetTypes.hpp"
#include "threading/CancellationToken.hpp"

namespace controllers {
    // Forward declare the callback type
    using ImportProgressCallback = std::function<void(
        std::string_view currentFile,
        uint32_t fileIndex,
        uint32_t totalFiles,
        float fileProgress
    )>;
}

namespace types
{
    class ImportFileScope;
    class ImportOutputClaims;
}

namespace pipeline
{
    struct ImportContext
    {
        importConfig::ImportFiles file;
        std::string fileName;
        std::string location;
        std::vector<unsigned char> header;
        std::string fileType;
        bool isValid = true;
        std::string errorMessage;
        uint32_t fileIndex = 0;
        uint32_t totalFiles = 0;
        controllers::ImportProgressCallback progressCallback;

        // Engine assets written by the importer's process(). Empty => the
        // controller falls back to the single deriveOutputPath(). Lets one
        // input file emit N outputs, each carrying its own asset type (e.g. one
        // .vfMesh per mesh in the model, plus extracted .vfImage textures).
        struct OutputAsset
        {
            std::string path;
            // COUNT => the controller resolves the type via assetTypeForContext().
            resource::AssetType type = resource::AssetType::COUNT;
        };
        std::vector<OutputAsset> outputFiles;

        // How process() writes an asset (VK-1938). The bytes wait beside `path` and are swapped in together with the
        // other outputs of this source file, once all of it succeeded: a failed or cancelled import leaves the old
        // assets alone. Throws when they cannot be written; let that pass, its text is the import's error. Call it on
        // the thread that runs process(). Set by the pipeline.
        std::function<void(const std::string& path, std::string_view bytes)> writeOutput;

        // Constructor with file and location (required since ImportFiles has explicit constructor)
        ImportContext(const importConfig::ImportFiles& f, std::string_view loc)
            : file(f), location(loc) {}

        // Move constructor and assignment
        ImportContext(ImportContext&&) = default;
        ImportContext& operator=(ImportContext&&) = default;

        // Copy constructor and assignment
        ImportContext(const ImportContext&) = default;
        ImportContext& operator=(const ImportContext&) = default;

        // Delete default constructor since ImportFiles requires explicit construction
        ImportContext() = delete;
    };

    // What became of one source file.
    struct ImportFileOutcome
    {
        // Set when the importer succeeded; its outputFiles are the files that were really written.
        std::optional<ImportContext> context;
        bool cancelled = false;
        // Why the file failed or, beside a context, which outputs could not be replaced.
        std::vector<std::string> errors;
    };

    // Called with every file whose stages succeeded, before its outputs are swapped in: completes outputFiles, and
    // registers with ImportFileScope::afterCommit() what belongs to the same commit. Runs on the thread that imports the
    // file.
    using OutputRecorder = std::function<void(ImportContext&, types::ImportFileScope&)>;

    class PipelineStage
    {
    public:
        virtual ~PipelineStage() = default;
        virtual std::optional<ImportContext> process(ImportContext context) = 0;
        virtual std::string getName() const = 0;
    };

    // The files being imported, in the order given. Its destructor waits for all of them.
    struct ImportRun
    {
        std::vector<std::future<ImportFileOutcome>> files;
        std::vector<std::jthread> threads;
    };

    class ImportPipeline
    {
    private:
        std::vector<std::unique_ptr<PipelineStage>> stages;

    public:
        void addStage(std::unique_ptr<PipelineStage> stage);
        ImportRun processFiles(
            const std::vector<importConfig::ImportFiles>& files,
            std::string_view location,
            controllers::ImportProgressCallback progressCallback = nullptr,
            threading::CancellationToken::Ptr cancelToken = nullptr,
            OutputRecorder recordOutputs = nullptr);

    private:
        ImportFileOutcome processFile(const importConfig::ImportFiles& file,
                                      std::string_view location,
                                      uint32_t fileIndex,
                                      uint32_t totalFiles,
                                      const controllers::ImportProgressCallback& progressCallback,
                                      const threading::CancellationToken::Ptr& cancelToken,
                                      const std::shared_ptr<types::ImportOutputClaims>& claims,
                                      const OutputRecorder& recordOutputs) const;
    };
}