#include "SharedReadStream.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <system_error>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>

namespace resource
{
    namespace
    {
        std::ifstream failedStream()
        {
            std::ifstream stream;
            stream.setstate(std::ios::failbit);
            return stream;
        }

        std::FILE* openSharedFile(const std::string& path)
        {
            std::wstring widePath;
            try
            {
                widePath = std::filesystem::path(path).native();
            }
            catch (const std::system_error&)
            {
                return nullptr; // not valid UTF-8, so it names no file
            }

            HANDLE handle = CreateFileW(widePath.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return nullptr;

            const int descriptor = _open_osfhandle(reinterpret_cast<std::intptr_t>(handle), _O_RDONLY | _O_BINARY);
            if (descriptor == -1)
            {
                CloseHandle(handle);
                return nullptr;
            }

            std::FILE* file = _fdopen(descriptor, "rb");
            if (!file)
                _close(descriptor); // closes the handle too
            return file;
        }
    }

    std::ifstream openSharedForRead(const std::string& path)
    {
        std::FILE* file = openSharedFile(path);
        return file ? std::ifstream(file) : failedStream();
    }
}
