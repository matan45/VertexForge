#include "SameOutputCheck.hpp"
#include "../types/ImportFileScope.hpp"

#include <filesystem>
#include <map>

namespace pipeline
{
    std::vector<std::optional<RepeatedOutput>> findRepeatedOutputs(const std::vector<PlannedOutput>& files)
    {
        using FirstFiles = std::map<std::filesystem::path, size_t, types::FileNameLess>;
        FirstFiles sources;
        FirstFiles outputs;

        std::vector<std::optional<RepeatedOutput>> repeated(files.size());
        for (size_t i = 0; i < files.size(); ++i)
        {
            if (files[i].sourcePath.empty())
                continue;
            const auto [source, isNewSource] = sources.try_emplace(files[i].sourcePath, i);
            if (!isNewSource)
                repeated[i] = {source->second, true};
            else if (!files[i].outputName.empty())
            {
                const auto [output, isNewOutput] = outputs.try_emplace(files[i].outputName, i);
                if (!isNewOutput)
                    repeated[i] = {output->second, false};
            }
        }
        return repeated;
    }
}
