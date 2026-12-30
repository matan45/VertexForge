#pragma once

#include "../ImportExport.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace pipeline
{
    struct PlannedOutput
    {
        std::string sourcePath; // empty when it is not a valid path; such a file repeats nothing
        std::string outputName; // "<stem>.<extension>"; empty when only the importer knows the real names
    };

    struct RepeatedOutput
    {
        size_t firstFile = 0;
        bool sameSource = false; // the same file twice, not two files that become one asset
    };

    // VK-1937: for each file the earlier file that it repeats, or nothing. Ignores case, as Windows does. Of three equal
    // files the second and the third both name the first.
    VF_IMPORT_API std::vector<std::optional<RepeatedOutput>> findRepeatedOutputs(
        const std::vector<PlannedOutput>& files);
}
