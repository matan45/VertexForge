#pragma once
#include <string>

namespace types
{
    class BRDFLUTExporter
    {
    public:
        // Throws when the file cannot be written; an unfinished one is never left behind, as only a missing
        // LUT is generated again.
        static void generateAndSave(const std::string& outputPath);
    };
}
