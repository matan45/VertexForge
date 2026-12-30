#pragma once
#include <vector>
#include <string>
#include <map>
#include <memory>
#include <functional>
#include <atomic>
#include "config/Config.hpp"
#include "../pipeline/Pipeline.hpp"
#include "../registry/AssetImporter.hpp"
#include "../ImportExport.hpp"

namespace controllers
{
    // Progress callback: (currentFile, fileIndex, totalFiles, fileProgress)
    // fileProgress: 0.0-1.0 for current file's sub-progress (e.g., mesh processing)
    using ImportProgressCallback = std::function<void(
        std::string_view currentFile,
        uint32_t fileIndex,
        uint32_t totalFiles,
        float fileProgress
    )>;

    // Result of a single file import
    struct ImportFileResult
    {
        std::string sourcePath;
        std::string fileName;
        std::string outputPath;
        std::string fileType;
        // Type of the asset at outputPath (one source file can emit meshes, textures and
        // animation clips). COUNT for failed results and formats without a .vfmeta type.
        resource::AssetType assetType = resource::AssetType::COUNT;
        bool success = false;
        std::string errorMessage;
        // Stopped by its token before anything was written. success is false, errorMessage is kImportCancelled.
        bool cancelled = false;
    };

    inline constexpr std::string_view kImportCancelled = "Cancelled";

    // Result of the entire import operation
    struct ImportResult
    {
        std::vector<ImportFileResult> fileResults;
        size_t successCount = 0;
        size_t failureCount = 0;
        size_t cancelledCount = 0; // not in failureCount
    };

#pragma warning(push)
#pragma warning(disable: 4251) // private static members don't need dll-interface
    class VF_IMPORT_API Import
    {
    private:
        inline static std::string location;
        inline static std::unique_ptr<pipeline::ImportPipeline> importPipeline;
        inline static std::atomic<uint32_t> activeImports{0};

    public:
        static ImportResult importFiles(const std::vector<importConfig::ImportFiles>& paths,
                                        ImportProgressCallback progressCallback = nullptr);
        // Same as importFiles, but writes into an explicit folder instead of the
        // process-wide location (which tracks the content browser). Used by the
        // MCP server so agent imports never redirect the user's next import, and
        // by the editor's ImportJobRunner (VK-1892).
        // Cancelling `cancelToken` (from createCancelToken()) stops this import only; without one it makes its own.
        static ImportResult importFilesInto(const std::vector<importConfig::ImportFiles>& paths,
                                            std::string_view targetLocation,
                                            ImportProgressCallback progressCallback = nullptr,
                                            threading::CancellationToken::Ptr cancelToken = nullptr);
        // VK-1844: breaks an existing .vfMesh of the project (absolute path) into <mesh>_fractured.vfMesh beside it, as
        // a mesh import with "Generate Fracture Data" does from the source file. 'options' are that importer's
        // fracture options by key, clamped to their ranges; what is not set has its default. When a Reimport of the
        // mesh is possible its .vfmeta records them, so that the Reimport rebuilds the pieces. Synchronous, cancelled
        // and waited for like an import; the result has one entry (more when something went wrong after the write).
        static ImportResult fractureMesh(const std::string& meshPath,
                                         const std::map<std::string, importConfig::ImportOptionValue>& options,
                                         ImportProgressCallback progressCallback = nullptr,
                                         threading::CancellationToken::Ptr cancelToken = nullptr);
        // VK-1892: main thread only, like getLocation(). An import running on another
        // thread takes a copy instead of reading the location itself.
        static void setLocation(std::string_view newLocation);
        static std::string getLocation();
        static void initialize();
        static void shutdown();

        // Add a custom pipeline stage (appended after built-in stages).
        static void addCustomStage(std::unique_ptr<pipeline::PipelineStage> stage);

        // Registry queries (built-in importers are registered on first use).
        static std::vector<import::FormatInfo> supportedFormats();
        static resource::AssetType assetTypeFor(const std::string& fileType);
        // Import-dialog options for a file extension (lowercase, no dot).
        static std::vector<import::ImportOptionDesc> optionsForExtension(const std::string& extension);

        // Full importer registration (plugins use this via PluginContext).
        // Register only during initialization; unregister drains in-flight
        // imports first so importer vtables stay valid until idle.
        static void registerImporter(std::unique_ptr<import::AssetImporter> importer,
                                     std::string_view ownerTag);
        static void unregisterImportersByOwner(std::string_view ownerTag);

        // Cancels every import and blocks until none is running.
        static void waitForIdle();
        // Any caller's import, the MCP server's included. Any thread.
        static bool isImporting();

        // VK-1901: one token per import, so that cancelling never reaches an import started later. Create it
        // before the import's thread starts: a cancel that comes first then counts too.
        static threading::CancellationToken::Ptr createCancelToken();
        // Every import that has a token now, the MCP server's included. Any thread.
        static void requestCancel();

    private:
        static void setupPipeline();
        static ImportResult waitForCompletion(pipeline::ImportRun run,
                                              ImportProgressCallback progressCallback,
                                              const std::vector<importConfig::ImportFiles>& originalPaths);
    };
#pragma warning(pop)
}
