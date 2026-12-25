#pragma once
#include <cstdint>
#include <string>

namespace render::ibl
{
    // The epoch AmbientCaptureScheduler bakes a source under: FNV-1a over the path, then over the number of times the
    // file behind it was reimported (VK-1900). A new path or a rewritten file restarts the bake, the same one does not.
    inline uint64_t sourceEpochFor(const std::string& path, uint32_t generation)
    {
        constexpr uint64_t PRIME = 1099511628211ull;
        uint64_t hash = 1469598103934665603ull;
        for (const unsigned char c : path) { hash ^= c; hash *= PRIME; }
        for (int shift = 0; shift < 32; shift += 8) { hash ^= (generation >> shift) & 0xFFu; hash *= PRIME; }
        return hash;
    }
}
