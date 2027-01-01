#include "AtomicFileWriter.hpp"

#include "AtomicFileReplace.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <system_error>
#include <thread>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <io.h>

namespace resource
{
    namespace fs = std::filesystem;

    namespace
    {
        constexpr auto commitPatience = std::chrono::seconds(1);
        constexpr auto commitRetryDelay = std::chrono::milliseconds(50);
        constexpr uint32_t maxTemporaryNames = 100;

        bool isInUse(uint32_t error)
        {
            return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || error == ERROR_USER_MAPPED_FILE;
        }

        std::string messageOf(uint32_t error)
        {
            return std::system_category().message(static_cast<int>(error));
        }

        // Returns nullptr and sets `error` when no file could be created.
        HANDLE createTemporaryFile(const fs::path& target, uint32_t& error)
        {
            for (uint32_t number = 1; number <= maxTemporaryNames; ++number)
            {
                fs::path name = target;
                name += number == 1 ? std::wstring(L".tmp") : L"." + std::to_wstring(number) + L".tmp";
                HANDLE file = CreateFileW(name.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE)
                    return file;

                error = GetLastError();
                if (!isInUse(error))
                    break; // whatever has that name is not ours: delete nothing
            }
            return nullptr;
        }

        // The stream gets a handle of its own, so closing it leaves `file` open.
        std::FILE* openStream(HANDLE file)
        {
            HANDLE copy = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
                return nullptr;

            const int descriptor = _open_osfhandle(reinterpret_cast<std::intptr_t>(copy), 0);
            if (descriptor == -1)
            {
                CloseHandle(copy);
                return nullptr;
            }

            std::FILE* stream = _fdopen(descriptor, "wb");
            if (!stream)
                _close(descriptor); // closes the copy too
            return stream;
        }

        // Through the handle, so it can only be the file this writer made.
        void deleteOpenFile(HANDLE file)
        {
            FILE_DISPOSITION_INFO_EX atOnce{};
            atOnce.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
            if (SetFileInformationByHandle(file, FileDispositionInfoEx, &atOnce, sizeof(atOnce)))
                return;

            FILE_DISPOSITION_INFO onLastClose{};
            onLastClose.DeleteFile = TRUE;
            SetFileInformationByHandle(file, FileDispositionInfo, &onLastClose, sizeof(onLastClose));
        }

        // Whether the drive of `file` can replace a file that is still open (with openSharedForRead). NTFS can, exFAT
        // cannot.
        bool canReplaceOpenFiles(HANDLE file)
        {
            DWORD features = 0;
            return !GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, &features, nullptr, 0) ||
                   (features & FILE_SUPPORTS_POSIX_UNLINK_RENAME) != 0;
        }

        bool isReadOnly(const fs::path& path)
        {
            const DWORD attributes = GetFileAttributesW(path.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0;
        }

        // 0 when the file could be replaced now, or does not exist.
        uint32_t replaceability(const fs::path& path, bool mayBeOpen)
        {
            if (isReadOnly(path))
                return ERROR_ACCESS_DENIED;

            // Without any sharing this fails for every file that is open.
            const DWORD sharing = mayBeOpen ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE : 0;
            HANDLE handle = CreateFileW(path.c_str(), DELETE, sharing, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
            if (handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(handle);
                return ERROR_SUCCESS;
            }
            const DWORD error = GetLastError();
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ERROR_SUCCESS : error;
        }

        // Runs the attempt until it succeeds, for as long as another program may just be reading the target.
        template <typename Attempt>
        uint32_t retryWhileInUse(const fs::path& target, Attempt attempt)
        {
            const auto deadline = std::chrono::steady_clock::now() + commitPatience;
            for (;;)
            {
                const uint32_t error = attempt();
                const bool mayPass = isInUse(error) || (error == ERROR_ACCESS_DENIED && !isReadOnly(target));
                if (error == ERROR_SUCCESS || !mayPass || std::chrono::steady_clock::now() >= deadline)
                    return error;
                std::this_thread::sleep_for(commitRetryDelay);
            }
        }

        // The rename would give the replaced file the spelling of `target`: rock.vfImage would become ROCK.vfImage. The
        // keys of a .vfpak are case-sensitive, so the scenes that name the old spelling would miss it in a game.
        fs::path withSpellingOnDisk(const fs::path& target)
        {
            WIN32_FIND_DATAW found{};
            const HANDLE search = FindFirstFileW(target.c_str(), &found);
            if (search == INVALID_HANDLE_VALUE)
                return target; // a new file
            FindClose(search);
            return target.parent_path() / found.cFileName;
        }

        std::string describeReplaceError(const fs::path& target, uint32_t error, bool mayBeOpen)
        {
            const std::string name = "'" + target.string() + "'";
            if (isInUse(error) && !mayBeOpen)
                return name + " is open, and its drive cannot replace an open file: wait until the scene has loaded it, "
                              "stop the sound that plays it, or close the program that uses it";
            if (isInUse(error))
                return name + " is in use by another program";
            if (isReadOnly(target))
                return name + " is read-only";
            return "cannot replace " + name + ": " + messageOf(error);
        }
    }

    AtomicFileWriter::AtomicFileWriter(fs::path target)
        : targetPath(std::move(target))
    {
        uint32_t reason = ERROR_SUCCESS;
        file = createTemporaryFile(targetPath, reason);
        if (file)
        {
            if (std::FILE* opened = openStream(file))
            {
                output = std::ofstream(opened); // does not close it by itself: finish() or discard() does
                return;
            }
            reason = ERROR_TOO_MANY_OPEN_FILES;
        }
        output.setstate(std::ios::failbit);
        fail("cannot write '" + targetPath.string() + "': " + messageOf(reason));
    }

    AtomicFileWriter::~AtomicFileWriter()
    {
        discard();
    }

    AtomicFileWriter::AtomicFileWriter(AtomicFileWriter&& other) noexcept
        : output(std::move(other.output))
          , targetPath(std::move(other.targetPath))
          , errorText(std::move(other.errorText))
          , file(std::exchange(other.file, nullptr))
          , finished(std::exchange(other.finished, false))
          , flushed(std::exchange(other.flushed, false))
    {
    }

    AtomicFileWriter& AtomicFileWriter::operator=(AtomicFileWriter&& other) noexcept
    {
        if (this != &other)
        {
            discard();
            output = std::move(other.output);
            targetPath = std::move(other.targetPath);
            errorText = std::move(other.errorText);
            file = std::exchange(other.file, nullptr);
            finished = std::exchange(other.finished, false);
            flushed = std::exchange(other.flushed, false);
        }
        return *this;
    }

    void AtomicFileWriter::writeText(std::string_view text)
    {
        std::string bytes;
        bytes.reserve(text.size() + text.size() / 16);
        for (const char c : text)
        {
            if (c == '\n')
                bytes += '\r';
            bytes += c;
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    bool AtomicFileWriter::finish()
    {
        if (finished)
            return true;
        if (!output.is_open())
            return false; // error() already says why

        output.exceptions(std::ios::goodbit); // the caller may have asked the stream to throw
        output.flush();
        const bool written = !output.fail();
        output.close();
        if (!written || output.fail())
            return fail("cannot write all of '" + targetPath.string() + "' (is the disk full?)");

        finished = true;
        return true;
    }

    bool AtomicFileWriter::prepareCommit()
    {
        if (!finish())
            return false;

        if (!flushed && !FlushFileBuffers(file))
        {
            const uint32_t reason = GetLastError();
            return fail("cannot write all of '" + targetPath.string() + "' to the disk: " + messageOf(reason));
        }
        flushed = true;

        const bool mayBeOpen = canReplaceOpenFiles(file);
        const uint32_t error = retryWhileInUse(targetPath, [&] { return replaceability(targetPath, mayBeOpen); });
        return error == ERROR_SUCCESS || fail(describeReplaceError(targetPath, error, mayBeOpen));
    }

    bool AtomicFileWriter::commit()
    {
        if (!prepareCommit())
            return false;

        const fs::path finalPath = withSpellingOnDisk(targetPath);
        const uint32_t error = retryWhileInUse(targetPath, [&] { return tryReplaceFileByHandle(file, finalPath); });
        if (error != ERROR_SUCCESS)
            return fail(describeReplaceError(targetPath, error, canReplaceOpenFiles(file)));

        CloseHandle(file);
        file = nullptr;
        finished = false;
        flushed = false;
        return true;
    }

    bool AtomicFileWriter::fail(std::string text)
    {
        errorText = std::move(text);
        discard();
        return false;
    }

    void AtomicFileWriter::discard()
    {
        if (output.is_open())
        {
            output.exceptions(std::ios::goodbit); // this runs in the destructor
            output.close();
        }
        if (file)
        {
            deleteOpenFile(file);
            CloseHandle(file);
            file = nullptr;
        }
        finished = false;
        flushed = false;
    }

    bool writeFileAtomically(const fs::path& target, std::string_view bytes, std::string& error)
    {
        AtomicFileWriter writer(target);
        writer.stream().write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (writer.commit())
            return true;
        error = writer.error();
        return false;
    }

    bool writeTextFileAtomically(const fs::path& target, std::string_view text, std::string& error)
    {
        AtomicFileWriter writer(target);
        writer.writeText(text);
        if (writer.commit())
            return true;
        error = writer.error();
        return false;
    }
}
