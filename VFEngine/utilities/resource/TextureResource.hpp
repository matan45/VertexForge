#pragma once
#include <string>
#include <istream>
#include "Types.hpp"

namespace resource
{
    class TextureResource
    {
    private:
        inline static const size_t chunkSize = 1024 * 1024;

    public:
        // Empty data when it fails. `error` then says why, without the path; the log names both.
        static TextureData loadTexture(std::string_view path, std::string* error = nullptr);
        static HDRData loadHDR(std::string_view path, std::string* error = nullptr);
    };

    class HDRReader
    {
    public:
        static void readHDR(std::istream& file, int width, int height, int channels, std::vector<float>& pixels);
    };

    class TGAReader
    {
    public:
        static void readTGA(std::istream& file, int width, int height,
                            std::vector<unsigned char>& pixelData);
    };
}
