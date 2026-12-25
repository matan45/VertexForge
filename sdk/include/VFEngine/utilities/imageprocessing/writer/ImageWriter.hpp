#pragma once
#include <string>
#include <vector>
#include <cstdint>

namespace imageprocessing
{
    class ImageWriter
    {
    public:
        // Write uncompressed .vfImage (single mip, BGRA format)
        // On failure, `error` gets why: this DLL's own log reaches no console
        static bool write(const std::string& outputPath,
                         uint32_t width, uint32_t height,
                         const std::vector<uint8_t>& rgbaData,
                         std::string* error = nullptr);
    };
}
