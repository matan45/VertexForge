#include "AtomicFileReplace.hpp"

#include "../print/Log.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace resource
{
    namespace fs = std::filesystem;

    namespace
    {
        enum class RenameKind
        {
            // Refuses a destination that is open, however it was opened. What MoveFileExW does.
            Plain,
            // Takes the name away from a destination that is still open, as long as every open handle shares
            // delete. Not every volume supports it (exFAT, some network shares).
            Posix
        };

        DWORD renameTo(HANDLE file, const fs::path& finalPath, RenameKind kind)
        {
            std::error_code ec;
            const std::wstring target = fs::absolute(finalPath, ec).native();
            if (ec)
                return ERROR_INVALID_NAME;

            const DWORD nameBytes = static_cast<DWORD>(target.size() * sizeof(wchar_t));
            std::vector<std::byte> buffer(sizeof(FILE_RENAME_INFO) + nameBytes); // zeroed, so the name ends with 0
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
            if (kind == RenameKind::Posix)
                info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            else
                info->ReplaceIfExists = TRUE;
            info->FileNameLength = nameBytes;
            std::memcpy(info->FileName, target.data(), nameBytes);

            const bool renamed = SetFileInformationByHandle(
                file, kind == RenameKind::Posix ? FileRenameInfoEx : FileRenameInfo, info,
                static_cast<DWORD>(buffer.size())) != FALSE;
            return renamed ? ERROR_SUCCESS : GetLastError();
        }

        DWORD renameOverOpenFile(const fs::path& tempPath, const fs::path& finalPath)
        {
            HANDLE handle = CreateFileW(tempPath.c_str(), DELETE | SYNCHRONIZE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return GetLastError();

            const DWORD error = renameTo(handle, finalPath, RenameKind::Posix);
            CloseHandle(handle);
            return error;
        }
    }

    bool flushFileToDisk(const fs::path& path)
    {
        // Shares write as well as read: callers legitimately flush a file they still hold open
        // through an fstream, and MSVC's iostreams open with _SH_DENYNO (read+write shared), so a
        // narrower share mode here would collide with their own handle.
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            vfLogError("flushFileToDisk: Cannot open {} (error {})", path.string(), GetLastError());
            return false;
        }

        const bool flushed = FlushFileBuffers(handle) != FALSE;
        const DWORD error = flushed ? 0 : GetLastError();
        CloseHandle(handle);

        if (!flushed)
            vfLogError("flushFileToDisk: Failed to flush {} (error {})", path.string(), error);
        return flushed;
    }

    bool replaceFileAtomically(const fs::path& tempPath, const fs::path& finalPath)
    {
        std::error_code ec;
        if (!fs::exists(tempPath, ec) || ec)
        {
            vfLogError("replaceFileAtomically: Replacement file {} does not exist", tempPath.string());
            return false;
        }

        // Order matters: the rename below only makes the *name* point at the new file. If the new
        // file's bytes are still in the page cache when power is lost, the name would resolve to a
        // complete-looking file with a truncated tail. std::ofstream exposes no handle, so the only
        // way to reach FlushFileBuffers is to reopen it.
        if (!flushFileToDisk(tempPath))
            return false;

        const uint32_t error = tryReplaceFile(tempPath, finalPath);
        if (error == ERROR_SUCCESS)
            return true;

        // Leaves BOTH files intact. A reader holding the destination open without FILE_SHARE_DELETE
        // (MSVC's ifstream) blocks the rename, and the right answer there is to keep the previous
        // complete file and let the caller retry — not to destroy it, which is what the
        // fs::remove-then-rename this replaced would already have done by now.
        vfLogError("replaceFileAtomically: Failed to replace {} with {} (error {})",
                   finalPath.string(), tempPath.string(), error);
        return false;
    }

    uint32_t tryReplaceFile(const fs::path& tempPath, const fs::path& finalPath)
    {
        // MoveFileExW with MOVEFILE_REPLACE_EXISTING is a single NTFS directory-entry transaction:
        // the destination name resolves to the complete old file until it resolves to the complete
        // new one, with no instant in between where it resolves to nothing. ReplaceFileW would also
        // work but is compound (backup-rename, rename, then ACL/attribute/stream merge) and so has
        // strictly more intermediate states, in exchange for preserving destination ACLs and
        // alternate data streams that a project-folder asset does not have.
        //
        // MOVEFILE_COPY_ALLOWED is deliberately absent: it degrades a rename into copy-then-delete,
        // which would reintroduce exactly the long non-atomic window this function exists to remove.
        // The caller's temp is always a sibling of the destination, so a same-volume rename is
        // always available.
        if (MoveFileExW(tempPath.c_str(), finalPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE)
            return ERROR_SUCCESS;

        const DWORD moveError = GetLastError();
        if (moveError != ERROR_ACCESS_DENIED && moveError != ERROR_SHARING_VIOLATION)
            return moveError;

        const DWORD renameError = renameOverOpenFile(tempPath, finalPath);
        if (renameError == ERROR_SUCCESS || renameError == ERROR_SHARING_VIOLATION)
            return renameError; // the second says "in use" where MoveFileExW only says "access denied"
        return moveError;
    }

    uint32_t tryReplaceFileByHandle(void* file, const fs::path& finalPath)
    {
        const DWORD posixError = renameTo(file, finalPath, RenameKind::Posix);
        if (posixError == ERROR_SUCCESS)
            return ERROR_SUCCESS;

        // After any error: volumes without POSIX renames refuse them with different codes.
        const DWORD plainError = renameTo(file, finalPath, RenameKind::Plain);
        if (plainError == ERROR_SUCCESS)
            return ERROR_SUCCESS;
        return posixError == ERROR_SHARING_VIOLATION ? posixError : plainError;
    }
}
