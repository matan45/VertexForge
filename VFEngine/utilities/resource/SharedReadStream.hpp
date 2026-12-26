#pragma once

#include <fstream>
#include <string>

namespace resource
{
    // Opens a file for reading and lets others replace or delete it meanwhile, which std::ifstream never
    // allows on Windows. The stream keeps reading the bytes it opened. For handles that stay open.
    //
    // The caller MUST call close(): a stream made from a FILE does not close it when it is destroyed.
    // On any failure the returned stream is not open and has its failbit set.
    std::ifstream openSharedForRead(const std::string& path);
}
