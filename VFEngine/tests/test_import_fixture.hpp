#pragma once

// Shared by test_import_failure and test_import_cancel (VK-1901, VK-1903): a folder that holds the source files and
// the assets imported from them, and source files small enough to write by hand.

#include <doctest.h>

#include <config/Config.hpp>
#include <controllers/Import.hpp>
#include <registry/AssetImporter.hpp>
#include <registry/builtin/BuiltinImporters.hpp>
#include <resource/AssetTypes.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace import_fixture
{
    namespace fs = std::filesystem;
    using Options = std::map<std::string, importConfig::ImportOptionValue>;

    inline constexpr std::string_view triangleObj =
        "o Solo\n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 1/1/1 2/2/1 3/3/1\n";

    inline constexpr std::string_view quadObj =
        "o Solo\n"
        "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 1/1/1 2/2/1 3/3/1 4/4/1\n";

    inline constexpr std::string_view twoMeshObj =
        "o TriA\n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 1/1/1 2/2/1 3/3/1\n"
        "o TriB\n"
        "v 2 0 0\nv 3 0 0\nv 2 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 4/4/2 5/5/2 6/6/2\n";

    inline constexpr std::string_view cubeObj =
        "o Cube\n"
        "v -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\n"
        "v -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n"
        "vt 0 0\n"
        "vn 0 0 -1\nvn 0 0 1\nvn 0 -1 0\nvn 0 1 0\nvn -1 0 0\nvn 1 0 0\n"
        "f 1/1/1 4/1/1 3/1/1 2/1/1\n"
        "f 5/1/2 6/1/2 7/1/2 8/1/2\n"
        "f 1/1/3 2/1/3 6/1/3 5/1/3\n"
        "f 4/1/4 8/1/4 7/1/4 3/1/4\n"
        "f 1/1/5 5/1/5 8/1/5 4/1/5\n"
        "f 2/1/6 3/1/6 7/1/6 6/1/6\n";

    // The same meshes with other bytes: every vertex at y = 1 moves up.
    inline std::string taller(std::string_view obj)
    {
        return std::regex_replace(std::string(obj), std::regex(R"((v \S+) 1 )"), "$1 3 ");
    }

    // One animated node and no mesh, as a clip-only export writes it.
    inline constexpr std::string_view clipDae = R"dae(<?xml version="1.0"?><COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_animations>
    <animation id="Mover-location-animation">
      <source id="Mover-location-input">
        <float_array id="Mover-location-input-array" count="2">0 1</float_array>
        <technique_common><accessor source="#Mover-location-input-array" count="2">
          <param name="TIME" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="Mover-location-output">
        <float_array id="Mover-location-output-array" count="6">0 0 0  1 0 0</float_array>
        <technique_common><accessor source="#Mover-location-output-array" count="2" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="Mover-location-interpolation">
        <Name_array id="Mover-location-interpolation-array" count="2">LINEAR LINEAR</Name_array>
        <technique_common><accessor source="#Mover-location-interpolation-array" count="2">
          <param name="INTERPOLATION" type="Name"/>
        </accessor></technique_common>
      </source>
      <sampler id="Mover-location-sampler">
        <input semantic="INPUT" source="#Mover-location-input"/>
        <input semantic="OUTPUT" source="#Mover-location-output"/>
        <input semantic="INTERPOLATION" source="#Mover-location-interpolation"/>
      </sampler>
      <channel source="#Mover-location-sampler" target="Mover/location"/>
    </animation>
  </library_animations>
  <library_visual_scenes><visual_scene id="Scene" name="Scene">
    <node id="Mover" name="Mover"><translate sid="location">0 0 0</translate></node>
  </visual_scene></library_visual_scenes>
  <scene><instance_visual_scene url="#Scene"/></scene>
</COLLADA>)dae";

    inline void append(std::string& bytes, uint32_t value, int byteCount)
    {
        for (int i = 0; i < byteCount; ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
    }

    // 16x16, uncompressed 24-bit.
    inline std::string tga(char shade)
    {
        std::string bytes;
        append(bytes, 0, 2);
        append(bytes, 2, 1); // uncompressed true-color
        append(bytes, 0, 9);
        append(bytes, 16, 2);
        append(bytes, 16, 2);
        append(bytes, 24, 1);
        append(bytes, 0, 1);
        return bytes + std::string(16 * 16 * 3, shade);
    }

    // A tenth of a second, mono, 16 bit.
    inline std::string wav(uint16_t step)
    {
        constexpr uint32_t rate = 8000;
        constexpr uint32_t frames = rate / 10;
        std::string bytes = "RIFF";
        append(bytes, 36 + frames * 2, 4);
        bytes += "WAVEfmt ";
        append(bytes, 16, 4);
        append(bytes, 1, 2); // PCM
        append(bytes, 1, 2);
        append(bytes, rate, 4);
        append(bytes, rate * 2, 4);
        append(bytes, 2, 2);
        append(bytes, 16, 2);
        bytes += "data";
        append(bytes, frames * 2, 4);
        for (uint32_t i = 0; i < frames; ++i)
            append(bytes, (i * step) % 8000, 2);
        return bytes;
    }

    // Recognised by their first bytes, unreadable after them.
    inline std::string brokenGlb() { return "glTF" + std::string(100, '\0'); }
    inline std::string brokenBmp() { return "BM" + std::string(100, '\0'); }
    inline std::string brokenWav() { return "RIFF" + std::string(4, '\0') + "WAVE" + std::string(100, '\x7f'); }

    struct ImportFolder
    {
        fs::path dir;

        explicit ImportFolder(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            import::builtin::ensureRegistered();
        }
        ~ImportFolder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        ImportFolder(const ImportFolder&) = delete;
        ImportFolder& operator=(const ImportFolder&) = delete;

        void put(const std::string& name, std::string_view bytes) const
        {
            std::ofstream file(dir / name, std::ios::binary);
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            REQUIRE(file.good());
        }

        controllers::ImportResult import(const std::vector<std::string>& names, const Options& options = {},
                                         controllers::ImportProgressCallback progressCallback = nullptr,
                                         threading::CancellationToken::Ptr cancelToken = nullptr) const
        {
            importConfig::ImportConfig config;
            config.customOptions = options;
            config.compressionMode = importConfig::TextureCompressionMode::Uncompressed; // BC7 is slow
            std::vector<importConfig::ImportFiles> files;
            for (const std::string& name : names)
                files.emplace_back((dir / name).string(), config);
            return controllers::Import::importFilesInto(files, dir.string(), std::move(progressCallback),
                                                        std::move(cancelToken));
        }

        // Every file and its bytes: equal snapshots mean that nothing was replaced, added or left behind.
        std::map<std::string, std::string> snapshot() const
        {
            std::map<std::string, std::string> files;
            for (const auto& entry : fs::directory_iterator(dir))
            {
                std::ifstream file(entry.path(), std::ios::binary);
                files[entry.path().filename().string()] = {std::istreambuf_iterator<char>(file), {}};
            }
            return files;
        }
    };

    // Whether an importer's own token, cancelled at its very end, still counts, and what happens without an output.
    class FakeImporter : public import::AssetImporter
    {
    public:
        FakeImporter(bool writesItsAsset, threading::CancellationToken::Ptr cancelAtTheEnd)
            : writesAsset(writesItsAsset), token(std::move(cancelAtTheEnd))
        {
        }

        std::vector<import::FormatInfo> formats() const override
        {
            return {{"VFTESTFMT", "Test Files", {"vftestfmt"}, "vfTestOut", resource::AssetType::COUNT, 1000}};
        }

        bool matches(const std::string& fileType, const import::DetectionInput& input) const override
        {
            constexpr std::string_view signature = "VFTESTFMT";
            return fileType == "VFTESTFMT" && input.header.size() >= signature.size() &&
                std::string(input.header.begin(), input.header.begin() + signature.size()) == signature;
        }

        void process(pipeline::ImportContext& context) override
        {
            if (writesAsset)
                std::ofstream(fs::path(context.location) / (context.fileName + ".vfTestOut")) << "written";
            if (token)
                token->cancel();
        }

    private:
        bool writesAsset;
        threading::CancellationToken::Ptr token;
    };

    struct FakeImporterScope
    {
        explicit FakeImporterScope(bool writesItsAsset, threading::CancellationToken::Ptr cancelAtTheEnd = nullptr)
        {
            controllers::Import::registerImporter(
                std::make_unique<FakeImporter>(writesItsAsset, std::move(cancelAtTheEnd)), "test_import_fixture");
        }
        ~FakeImporterScope() { controllers::Import::unregisterImportersByOwner("test_import_fixture"); }
        FakeImporterScope(const FakeImporterScope&) = delete;
        FakeImporterScope& operator=(const FakeImporterScope&) = delete;
    };
}
