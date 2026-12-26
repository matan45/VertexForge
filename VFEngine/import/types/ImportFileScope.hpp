#pragma once

#include "resource/AtomicFileWriter.hpp"
#include "threading/CancellationToken.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Internal to Import.dll: what the types share while one source file is being imported (VK-1901, VK-1903).
namespace types
{
    // Not a failure: the pipeline reports the file as cancelled. A catch that swallows errors must let it pass.
    class ImportCancelled : public std::runtime_error
    {
    public:
        ImportCancelled() : std::runtime_error("Cancelled") {}
    };

    // An output could not be written. It fails the whole source file, also where a decode error only skips a part.
    class AssetWriteError : public std::runtime_error
    {
    public:
        using std::runtime_error::runtime_error;
    };

    // One source file being imported on this thread. Its outputs wait beside their targets until the whole file
    // succeeded; a scope that ends without commit() deletes them, and every old asset is still there.
    class ImportFileScope
    {
    public:
        explicit ImportFileScope(threading::CancellationToken::Ptr cancelToken);
        ~ImportFileScope();
        ImportFileScope(const ImportFileScope&) = delete;
        ImportFileScope& operator=(const ImportFileScope&) = delete;

        // The innermost scope of this thread, or nullptr.
        static ImportFileScope* current();

        std::atomic<bool>* cancelFlag() const { return token ? token->flag() : nullptr; }

        // The same target twice: the later one wins, as it did when both wrote the file itself.
        void stage(resource::AtomicFileWriter&& writer);
        void afterCommit(std::filesystem::path target, std::function<void()> action);
        void addProblem(std::string text) { problems.push_back(std::move(text)); }

        // Swaps every output in, then runs the actions whose target was swapped. Returns what went wrong, the
        // problems included. A target in use is found before the first swap, and then nothing is replaced.
        // Holds lockImportOutputs() meanwhile.
        std::vector<std::string> commit();
        // Whether commit() could not replace this target.
        bool failed(const std::filesystem::path& target) const;

    private:
        threading::CancellationToken::Ptr token;
        ImportFileScope* previous = nullptr;
        std::vector<resource::AtomicFileWriter> staged;
        std::vector<std::pair<std::filesystem::path, std::function<void()>>> actions;
        std::vector<std::filesystem::path> failedTargets;
        std::vector<std::string> problems;
    };

    // VK-1844: for whoever rewrites the .vfmeta of an output. Two imports can write the same asset (two runs of the
    // fracture tool, or one beside a Reimport), and the pieces of one must not end up with the centres of the other.
    // Not recursive: an afterCommit() action runs under it already.
    [[nodiscard]] std::unique_lock<std::mutex> lockImportOutputs();

    // nullptr outside a scope.
    std::atomic<bool>* importCancelFlag();
    // Never call this where a C library or a running job is still on the stack or holds a reference to it.
    void throwIfImportCancelled();

    // The two ends of writing an output. Both throw AssetWriteError. finishOutput() leaves the file to the scope;
    // without one (a type called directly) it replaces the target at once.
    resource::AtomicFileWriter openOutput(const std::filesystem::path& target);
    void finishOutput(resource::AtomicFileWriter writer);

    // Runs the action once `target` was replaced: at once without a scope, never when the import fails.
    void afterOutputCommitted(std::filesystem::path target, std::function<void()> action);

    // For a part of the file that could not be made although the rest is imported: the user sees it as an error of
    // this file, beside the assets that were written. Only logged without a scope.
    void reportImportProblem(std::string text);
}
