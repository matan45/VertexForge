#include "ImportFileScope.hpp"

#include "print/Log.hpp"

#include <algorithm>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace types
{
    namespace
    {
        thread_local ImportFileScope* currentScope = nullptr;
        std::mutex outputsMutex;

        int compareFileNames(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            const std::wstring first = a.lexically_normal().native();
            const std::wstring second = b.lexically_normal().native();
            return CompareStringOrdinal(first.c_str(), static_cast<int>(first.size()), second.c_str(),
                                        static_cast<int>(second.size()), TRUE);
        }

        bool namesSameFile(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            return compareFileNames(a, b) == CSTR_EQUAL;
        }
    }

    bool FileNameLess::operator()(const std::filesystem::path& a, const std::filesystem::path& b) const
    {
        return compareFileNames(a, b) == CSTR_LESS_THAN;
    }

    const std::string* ImportOutputClaims::ownerOf(const std::filesystem::path& target) const
    {
        const auto it = owners.find(target);
        return it == owners.end() ? nullptr : &it->second;
    }

    void ImportOutputClaims::claim(const std::filesystem::path& target, const std::string& source)
    {
        owners.try_emplace(target, source);
    }

    ImportFileScope::ImportFileScope(threading::CancellationToken::Ptr cancelToken,
                                     std::shared_ptr<ImportOutputClaims> claims, std::string source)
        : token(std::move(cancelToken))
          , outputClaims(std::move(claims))
          , sourcePath(std::move(source))
          , previous(std::exchange(currentScope, this))
    {
    }

    ImportFileScope::~ImportFileScope()
    {
        currentScope = previous;
    }

    ImportFileScope* ImportFileScope::current()
    {
        return currentScope;
    }

    void ImportFileScope::stage(resource::AtomicFileWriter&& writer)
    {
        const auto same = std::ranges::find_if(staged, [&](const resource::AtomicFileWriter& other)
        {
            return namesSameFile(other.target(), writer.target());
        });
        if (same != staged.end())
            *same = std::move(writer);
        else
            staged.push_back(std::move(writer));
    }

    void ImportFileScope::afterCommit(std::filesystem::path target, std::function<void()> action)
    {
        actions.emplace_back(std::move(target), std::move(action));
    }

    std::string ImportFileScope::findObstacle(std::vector<resource::AtomicFileWriter>& outputs) const
    {
        for (const resource::AtomicFileWriter& output : outputs)
        {
            const std::string* owner = outputClaims ? outputClaims->ownerOf(output.target()) : nullptr;
            if (owner && *owner != sourcePath)
                return "'" + output.target().filename().string() + "' was already written by '" + *owner +
                    "' in the same import. Rename one of the files or import it into another folder.";
        }

        for (resource::AtomicFileWriter& output : outputs)
        {
            if (!output.prepareCommit())
                return output.error();
        }
        return {};
    }

    std::vector<std::string> ImportFileScope::commit()
    {
        const auto lock = lockImportOutputs();
        std::vector<resource::AtomicFileWriter> outputs = std::exchange(staged, {});
        const auto pendingActions = std::exchange(actions, {});

        if (std::string obstacle = findObstacle(outputs); !obstacle.empty())
        {
            for (const resource::AtomicFileWriter& output : outputs)
                failedTargets.push_back(output.target());
            // Also what the importer wrote itself: without its action it is not completed.
            for (const auto& [target, action] : pendingActions)
                failedTargets.push_back(target);
            return {std::move(obstacle)};
        }

        std::vector<std::string> errors = std::exchange(problems, {});
        for (resource::AtomicFileWriter& output : outputs)
        {
            if (!output.commit())
            {
                errors.push_back(output.error());
                failedTargets.push_back(output.target());
            }
            else if (outputClaims)
            {
                outputClaims->claim(output.target(), sourcePath);
            }
        }

        for (const auto& [target, action] : pendingActions)
        {
            if (failed(target))
                continue;
            try
            {
                action();
            }
            catch (const std::exception& e)
            {
                errors.push_back("'" + target.string() + "' was imported, but not completed: " + e.what());
            }
        }
        return errors;
    }

    bool ImportFileScope::failed(const std::filesystem::path& target) const
    {
        return std::ranges::any_of(failedTargets, [&](const std::filesystem::path& other)
        {
            return namesSameFile(other, target);
        });
    }

    std::unique_lock<std::mutex> lockImportOutputs()
    {
        return std::unique_lock(outputsMutex);
    }

    std::atomic<bool>* importCancelFlag()
    {
        return currentScope ? currentScope->cancelFlag() : nullptr;
    }

    void throwIfImportCancelled()
    {
        const std::atomic<bool>* flag = importCancelFlag();
        if (flag && flag->load(std::memory_order_acquire))
            throw ImportCancelled();
    }

    resource::AtomicFileWriter openOutput(const std::filesystem::path& target)
    {
        resource::AtomicFileWriter writer(target);
        if (!writer.isOpen())
            throw AssetWriteError(writer.error());
        return writer;
    }

    void finishOutput(resource::AtomicFileWriter writer)
    {
        if (!writer.finish())
            throw AssetWriteError(writer.error());

        if (currentScope)
            currentScope->stage(std::move(writer));
        else if (!writer.commit())
            throw AssetWriteError(writer.error());
    }

    void afterOutputCommitted(std::filesystem::path target, std::function<void()> action)
    {
        if (currentScope)
            currentScope->afterCommit(std::move(target), std::move(action));
        else
            action();
    }

    void reportImportProblem(std::string text)
    {
        if (currentScope)
            currentScope->addProblem(std::move(text)); // the pipeline logs it with the file's name
        else
            vfLogError("{}", text);
    }
}
