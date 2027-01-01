#pragma once
#include "Log.hpp"

#include <atomic>
#include <cstddef>
#include <string>

// Only for the .cpp file with main(): it defines the symbol that every DLL of the process looks up (util::LogHost).
extern "C" { __declspec(dllexport) std::atomic<const util::LogHost*> vfLogHost{nullptr}; }

namespace util
{
    inline bool hostAccepts(LogLevel level, bool script) noexcept
    {
        return acceptsHere(level, script);
    }

    inline void hostWrite(LogLevel level, const char* text, std::size_t length) noexcept
    {
        try
        {
            writeHere(level, std::string(text, length));
        }
        catch (...)
        {
            // A log line never ends the process.
        }
    }

    inline constexpr LogHost processLogHost{hostAccepts, hostWrite};

    // First thing in main().
    inline void installLogHost()
    {
        // Created before the guard, so it is destroyed after it: DLLs may log while the process exits.
        spdlog::default_logger();
        static struct Guard
        {
            ~Guard() { vfLogHost.store(nullptr, std::memory_order_release); }
        } guard;
        vfLogHost.store(&processLogHost, std::memory_order_release);
    }
}
