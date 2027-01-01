#pragma once

#include <utility>

namespace services
{
    // Runs `fn` when the scope is left by any path, including an exception.
    template <typename F>
    struct ScopeExit
    {
        F fn;
        explicit ScopeExit(F&& f) : fn(std::move(f)) {}
        ~ScopeExit() { fn(); }
        ScopeExit(const ScopeExit&) = delete;
        ScopeExit& operator=(const ScopeExit&) = delete;
    };
}
