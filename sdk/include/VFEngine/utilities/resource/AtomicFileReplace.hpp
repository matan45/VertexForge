#pragma once

#include <cstdint>
#include <filesystem>

namespace resource
{
    // Forces the file's bytes past the OS write cache. std::ofstream::flush()/close() only drain
    // the CRT and page cache, and iostreams expose no handle, so this reopens the path purely to
    // call FlushFileBuffers on it.
    bool flushFileToDisk(const std::filesystem::path& path);

    // Durably replaces finalPath with the contents of tempPath.
    //
    // The destination name never resolves to "absent": the swap is a single directory-level commit
    // (tryReplaceFile below), so an interrupted call leaves either the previous complete file or the
    // new complete file in place — never a hole.
    //
    // tempPath's bytes are pushed past the OS cache before the swap, so the file that survives a
    // power loss is complete rather than a plausible-looking prefix. std::ostream::flush() only
    // reaches the cache, which is why callers must not rely on it alone.
    //
    // On success tempPath no longer exists. On failure both files are left as they are: the caller
    // retries or deletes tempPath.
    bool replaceFileAtomically(const std::filesystem::path& tempPath,
                               const std::filesystem::path& finalPath);

    // The rename alone, without the flush and without logging, for a caller that retries.
    // Returns 0, or the Windows error code.
    //
    // A destination somebody still reads can be replaced when every open handle shares delete
    // (openSharedForRead): those handles keep the old bytes. Any other open handle refuses it.
    uint32_t tryReplaceFile(const std::filesystem::path& tempPath,
                            const std::filesystem::path& finalPath);

    // The same for the writer of the new file, through its still open HANDLE (which needs DELETE access). With the
    // file closed, another program could open it before the rename.
    uint32_t tryReplaceFileByHandle(void* file, const std::filesystem::path& finalPath);
}
