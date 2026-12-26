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

        // Every path of one import is built from the same folder, so the spelling differs in case at most.
        bool namesSameFile(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            const std::wstring first = a.lexically_normal().native();
            const std::wstring second = b.lexically_normal().native();
            return CompareStringOrdinal(first.c_str(), static_cast<int>(first.size()), second.c_str(),
                                        static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
        }
    }

    ImportFileScope::ImportFileScope(threading::CancellationToken::Ptr cancelToken)
        : token(std::move(cancelToken))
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

    std::vector<std::string> ImportFileScope::commit()
    {
        const auto lock = lockImportOutputs();
        std::vector<resource::AtomicFileWriter> outputs = std::exchange(staged, {});
        const auto pendingActions = std::exchange(actions, {});

        for (resource::AtomicFileWriter& output : outputs)
        {
            if (output.prepareCommit())
                continue;

            for (const resource::AtomicFileWriter& other : outputs)
                failedTargets.push_back(other.target());
            return {output.error()};
        }

        std::vector<std::string> errors = std::exchange(problems, {});
        for (resource::AtomicFileWriter& output : outputs)
        {
            if (!output.commit())
            {
                errors.push_back(output.error());
                failedTargets.push_back(output.target());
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
