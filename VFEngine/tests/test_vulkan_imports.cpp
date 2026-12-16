#include <doctest.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// ============================================================
// VK-1832: Editor.exe and Runtime.exe imported 76 functions straight from the Vulkan loader DLL (vulkan-1.dll), all of
// them from Dear ImGui's Vulkan backend: the imgui project linked the loader's import library, which premake put into
// imgui.lib. Streamline's ProgrammingGuide (section 2.1) asks that sl.interposer.dll be the only Vulkan dependency, so
// that every Vulkan call passes through it. Now every Vulkan entry point starts from the interposer's
// vkGetInstanceProcAddr (core::vulkanInstanceProcAddr, graphics/core/VulkanLoader.hpp):
//   - core::Device::createInstance initialises vulkan-hpp's dispatcher with it;
//   - GLFW gets it through glfwInitVulkanLoader before glfwInit (Window::initWindow, called from MainLoop);
//   - Dear ImGui's backend is built with IMGUI_IMPL_VULKAN_NO_PROTOTYPES (imgui project only, never imconfig.h) and
//     loads its functions through that dispatcher (ImGui_ImplVulkan_LoadFunctions in ImguiRender::init).
// Multi-viewports stay off: Dear ImGui would create extra swapchains through the interposer, and DLSS-G supports one.
//
// A small bounds-checked PE32+ import reader checks the built executables (normal and delay-load imports); the call
// sites, which need Vulkan, GLFW and the Streamline SDK, are pinned as source text.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    constexpr const char* kVulkanLoaderDll = "vulkan-1.dll";
    constexpr const char* kInterposerDll = "sl.interposer.dll";

    // ---------- PE32+ import reader ----------

    struct ImportedDll
    {
        std::string name;                   // lowercased, e.g. "kernel32.dll"
        std::vector<std::string> functions; // imported by name (ordinal imports are skipped)
        bool delayLoad = false;             // from the delay-load import directory
    };

    struct PeImports
    {
        bool ok = false;   // false: not a well-formed x64 PE32+ image (dlls is then empty)
        std::string error; // why, when !ok
        std::vector<ImportedDll> dlls;
    };

    struct Section
    {
        uint32_t virtualAddress = 0;
        uint32_t virtualSize = 0;
        uint32_t rawSize = 0;
        uint32_t rawOffset = 0;
    };

    // The image's bytes. Every read is bounds-checked: a malformed image gives nullopt, never a read past the end.
    class PeFile
    {
    public:
        explicit PeFile(const std::string& bytes) : bytes(bytes) {}

        bool contains(uint64_t offset, uint64_t size) const
        {
            return offset <= bytes.size() && size <= bytes.size() - offset;
        }

        // A little-endian unsigned integer.
        template <typename T>
        std::optional<T> read(uint64_t offset) const
        {
            if (!contains(offset, sizeof(T)))
                return std::nullopt;
            uint64_t value = 0;
            for (size_t i = 0; i < sizeof(T); ++i)
                value |= static_cast<uint64_t>(static_cast<unsigned char>(bytes[static_cast<size_t>(offset) + i])) << (8 * i);
            return static_cast<T>(value);
        }

        // The NUL-terminated string at `offset`, or nullopt when no NUL follows within the file and 4096 bytes.
        std::optional<std::string> cString(uint64_t offset) const
        {
            constexpr uint64_t kMaxLength = 4096;
            if (offset >= bytes.size())
                return std::nullopt;
            const uint64_t available = bytes.size() - offset;
            const uint64_t window = available < kMaxLength + 1 ? available : kMaxLength + 1;
            const std::string_view text(bytes.data() + offset, static_cast<size_t>(window));
            const size_t nul = text.find('\0');
            if (nul == std::string_view::npos)
                return std::nullopt;
            return std::string(text.substr(0, nul));
        }

    private:
        const std::string& bytes;
    };

    std::string lowercase(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    PeImports readPeImports(const std::string& bytes)
    {
        constexpr uint32_t kMaxDlls = 4096;
        constexpr uint32_t kMaxFunctions = 1u << 16;
        constexpr uint64_t kOrdinalFlag = 0x8000000000000000ull;

        PeImports result;
        const auto fail = [&result](std::string why) {
            result.ok = false;
            result.error = std::move(why);
            result.dlls.clear();
            return result;
        };
        const PeFile file(bytes);

        // DOS header -> NT headers (IMAGE_FILE_HEADER, then IMAGE_OPTIONAL_HEADER64).
        const auto dosMagic = file.read<uint16_t>(0);
        if (!dosMagic || *dosMagic != 0x5A4D) // "MZ"
            return fail("no MZ header");
        const auto ntOffset = file.read<uint32_t>(0x3C); // e_lfanew
        if (!ntOffset)
            return fail("truncated DOS header");
        const uint64_t nt = *ntOffset;
        const auto signature = file.read<uint32_t>(nt);
        if (!signature || *signature != 0x00004550) // "PE\0\0"
            return fail("no PE signature");
        const uint64_t fileHeader = nt + 4;
        const auto machine = file.read<uint16_t>(fileHeader);
        const auto sectionCount = file.read<uint16_t>(fileHeader + 2);
        const auto optionalSize = file.read<uint16_t>(fileHeader + 16);
        if (!machine || !sectionCount || !optionalSize)
            return fail("truncated file header");
        if (*machine != 0x8664) // IMAGE_FILE_MACHINE_AMD64
            return fail("not an x64 image");
        const uint64_t optional = fileHeader + 20;
        const auto optionalMagic = file.read<uint16_t>(optional);
        if (!optionalMagic || *optionalMagic != 0x20B) // IMAGE_NT_OPTIONAL_HDR64_MAGIC
            return fail("not a PE32+ image");
        const auto directoryCount = file.read<uint32_t>(optional + 108); // NumberOfRvaAndSizes
        if (!directoryCount)
            return fail("truncated optional header");

        std::vector<Section> sections;
        const uint64_t sectionTable = optional + *optionalSize;
        for (uint32_t i = 0; i < *sectionCount; ++i)
        {
            const uint64_t at = sectionTable + 40ull * i; // IMAGE_SECTION_HEADER
            const auto virtualSize = file.read<uint32_t>(at + 8);
            const auto virtualAddress = file.read<uint32_t>(at + 12);
            const auto rawSize = file.read<uint32_t>(at + 16);
            const auto rawOffset = file.read<uint32_t>(at + 20);
            if (!virtualSize || !virtualAddress || !rawSize || !rawOffset)
                return fail("truncated section table");
            sections.push_back({*virtualAddress, *virtualSize, *rawSize, *rawOffset});
        }

        // The file offset of `size` bytes at `rva`, when they lie inside one section's data in the file.
        const auto offsetOf = [&sections, &file](uint64_t rva, uint64_t size) -> std::optional<uint64_t> {
            for (const Section& section : sections)
            {
                if (rva < section.virtualAddress)
                    continue;
                const uint64_t delta = rva - section.virtualAddress;
                const uint64_t inFile = (section.virtualSize == 0 || section.rawSize < section.virtualSize)
                                            ? section.rawSize
                                            : section.virtualSize;
                if (delta >= inFile || size > inFile - delta)
                    continue;
                const uint64_t offset = static_cast<uint64_t>(section.rawOffset) + delta;
                if (!file.contains(offset, size))
                    return std::nullopt;
                return offset;
            }
            return std::nullopt;
        };

        // Data directory `index` as {rva, size}; {0, 0} when the image has none; nullopt when it is cut off.
        const auto directory = [&](uint32_t index) -> std::optional<std::pair<uint32_t, uint32_t>> {
            if (index >= *directoryCount || 112ull + 8ull * (index + 1ull) > *optionalSize)
                return std::pair<uint32_t, uint32_t>{0, 0};
            const auto rva = file.read<uint32_t>(optional + 112 + 8ull * index);
            const auto size = file.read<uint32_t>(optional + 112 + 8ull * index + 4);
            if (!rva || !size)
                return std::nullopt;
            return std::pair<uint32_t, uint32_t>{*rva, *size};
        };

        // The names of a 64-bit thunk table (up to its zero entry); false when the table is malformed.
        const auto readNames = [&](uint64_t tableRva, std::vector<std::string>& names) -> bool {
            for (uint32_t i = 0; i < kMaxFunctions; ++i)
            {
                const auto at = offsetOf(tableRva + 8ull * i, 8);
                if (!at)
                    return false;
                const uint64_t entry = file.read<uint64_t>(*at).value();
                if (entry == 0)
                    return true;
                if ((entry & kOrdinalFlag) != 0)
                    continue; // imported by ordinal
                if (entry > 0x7FFFFFFFull)
                    return false; // bits 62..31 of a name entry must be zero
                const auto hintAt = offsetOf(entry, 2); // IMAGE_IMPORT_BY_NAME: Hint, then Name
                if (!hintAt)
                    return false;
                const auto name = file.cString(*hintAt + 2);
                if (!name)
                    return false;
                names.push_back(*name);
            }
            return false; // no zero entry
        };

        const auto dllName = [&](uint64_t nameRva) -> std::optional<std::string> {
            const auto at = offsetOf(nameRva, 1);
            if (!at)
                return std::nullopt;
            const auto name = file.cString(*at);
            if (!name)
                return std::nullopt;
            return lowercase(*name);
        };

        // Import directory: IMAGE_IMPORT_DESCRIPTOR[], up to an all-zero entry.
        const auto imports = directory(1);
        if (!imports)
            return fail("truncated import data directory");
        if (imports->first != 0)
        {
            for (uint32_t i = 0;; ++i)
            {
                if (i == kMaxDlls)
                    return fail("unterminated import directory");
                const auto at = offsetOf(imports->first + 20ull * i, 20);
                if (!at)
                    return fail("import descriptor outside the image's data");
                const uint32_t lookupTable = file.read<uint32_t>(*at).value(); // OriginalFirstThunk
                const uint32_t nameRva = file.read<uint32_t>(*at + 12).value();
                const uint32_t addressTable = file.read<uint32_t>(*at + 16).value(); // FirstThunk
                if (lookupTable == 0 && nameRva == 0 && addressTable == 0)
                    break;

                ImportedDll dll;
                const auto name = dllName(nameRva);
                if (!name)
                    return fail("unreadable imported DLL name");
                dll.name = *name;
                if (!readNames(lookupTable != 0 ? lookupTable : addressTable, dll.functions))
                    return fail("unreadable import names of " + dll.name);
                result.dlls.push_back(std::move(dll));
            }
        }

        // Delay-load import directory: IMAGE_DELAYLOAD_DESCRIPTOR[], up to an all-zero entry.
        const auto delayed = directory(13);
        if (!delayed)
            return fail("truncated delay-load data directory");
        if (delayed->first != 0)
        {
            for (uint32_t i = 0;; ++i)
            {
                if (i == kMaxDlls)
                    return fail("unterminated delay-load directory");
                const auto at = offsetOf(delayed->first + 32ull * i, 32);
                if (!at)
                    return fail("delay-load descriptor outside the image's data");
                const uint32_t attributes = file.read<uint32_t>(*at).value();
                const uint32_t nameRva = file.read<uint32_t>(*at + 4).value();
                const uint32_t addressTable = file.read<uint32_t>(*at + 12).value();
                const uint32_t nameTable = file.read<uint32_t>(*at + 16).value();
                if (attributes == 0 && nameRva == 0 && addressTable == 0 && nameTable == 0)
                    break;
                if ((attributes & 1u) == 0)
                    return fail("delay-load descriptor holds addresses, not RVAs"); // pre-VC7 format, never x64
                if (nameTable == 0)
                    return fail("delay-load descriptor without an import name table");

                ImportedDll dll;
                dll.delayLoad = true;
                const auto name = dllName(nameRva);
                if (!name)
                    return fail("unreadable delay-loaded DLL name");
                dll.name = *name;
                if (!readNames(nameTable, dll.functions))
                    return fail("unreadable delay-load names of " + dll.name);
                result.dlls.push_back(std::move(dll));
            }
        }

        result.ok = true;
        return result;
    }

    const ImportedDll* findDll(const PeImports& imports, std::string_view name, bool delayLoad)
    {
        for (const ImportedDll& dll : imports.dlls)
        {
            if (dll.name == name && dll.delayLoad == delayLoad)
                return &dll;
        }
        return nullptr;
    }

    std::string joined(const std::vector<std::string>& names)
    {
        std::string text;
        for (const std::string& name : names)
            text += (text.empty() ? "" : ", ") + name;
        return text;
    }

    fs::path runningExecutable()
    {
        std::wstring buffer(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (length == 0)
                return {};
            if (length < buffer.size())
            {
                buffer.resize(length);
                return fs::path(buffer);
            }
            if (buffer.size() >= 32768)
                return {};
            buffer.resize(buffer.size() * 2);
        }
    }

    fs::path builtExe(const char* app)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "repo root not found");
        return *root / "bin" / app / repo_scan::thisConfiguration() / "x64" / (std::string(app) + ".exe");
    }

    // ---------- source helpers ----------

    fs::path repoRoot()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        return *root;
    }

    std::string readRepoFile(const fs::path& relative)
    {
        const fs::path path = repoRoot() / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        return repo_scan::readFile(path);
    }

    std::string withoutWhitespace(std::string code)
    {
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // A C++ source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        return withoutWhitespace(repo_scan::stripComments(readRepoFile(relative)));
    }

    // Lua source without its comments ("--" to the end of the line, and "--[[ ]]" / "--[==[ ]==]" blocks). Short
    // strings and long strings ([[ ]], [==[ ]==]) are kept: a name in a string counts, a name in a comment does not.
    std::string stripLuaComments(const std::string& source)
    {
        // The level of the long bracket "[", N "=", "[" that opens at `at`, or -1.
        const auto openingLevel = [&source](size_t at) -> int {
            if (at >= source.size() || source[at] != '[')
                return -1;
            size_t i = at + 1;
            int level = 0;
            while (i < source.size() && source[i] == '=')
            {
                ++level;
                ++i;
            }
            return (i < source.size() && source[i] == '[') ? level : -1;
        };
        // The index just past the closing "]", `level` "=", "]" found from `from`; the end of the source when unclosed.
        const auto closingEnd = [&source](size_t from, int level) -> size_t {
            const std::string close = "]" + std::string(static_cast<size_t>(level), '=') + "]";
            const size_t at = source.find(close, from);
            return at == std::string::npos ? source.size() : at + close.size();
        };

        std::string out;
        out.reserve(source.size());
        size_t i = 0;
        while (i < source.size())
        {
            const char c = source[i];
            if (c == '-' && i + 1 < source.size() && source[i + 1] == '-')
            {
                const int level = openingLevel(i + 2);
                if (level >= 0)
                {
                    const size_t end = closingEnd(i + 2 + static_cast<size_t>(level) + 2, level);
                    for (size_t k = i; k < end; ++k)
                    {
                        if (source[k] == '\n')
                            out += '\n'; // keep the line structure
                    }
                    i = end;
                }
                else
                {
                    const size_t lineEnd = source.find('\n', i);
                    i = lineEnd == std::string::npos ? source.size() : lineEnd; // the newline itself is kept
                }
                continue;
            }
            if (c == '"' || c == '\'')
            {
                out += c;
                ++i;
                while (i < source.size())
                {
                    const char s = source[i];
                    out += s;
                    ++i;
                    if (s == '\\' && i < source.size())
                    {
                        out += source[i];
                        ++i;
                    }
                    else if (s == c || s == '\n')
                    {
                        break;
                    }
                }
                continue;
            }
            const int level = openingLevel(i);
            if (level >= 0)
            {
                const size_t end = closingEnd(i + static_cast<size_t>(level) + 2, level);
                out.append(source, i, end - i);
                i = end;
                continue;
            }
            out += c;
            ++i;
        }
        return out;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    bool isCppSource(const fs::path& path)
    {
        const std::string extension = path.extension().string();
        return extension == ".cpp" || extension == ".hpp" || extension == ".h" || extension == ".inl";
    }
}

TEST_SUITE("VulkanImports")
{
    TEST_CASE("the PE import reader reads the running Tests.exe")
    {
        const fs::path self = runningExecutable();
        REQUIRE_MESSAGE(!self.empty(), "GetModuleFileNameW failed");
        const std::string bytes = repo_scan::readFile(self);
        REQUIRE_MESSAGE(!bytes.empty(), "could not read " << self.string());

        const PeImports imports = readPeImports(bytes);
        REQUIRE_MESSAGE(imports.ok, "not read: " << imports.error);

        // Every executable imports kernel32.dll at load time, by name.
        const ImportedDll* kernel32 = findDll(imports, "kernel32.dll", false);
        REQUIRE(kernel32 != nullptr);
        CHECK_FALSE(kernel32->functions.empty());
        CHECK(std::find(kernel32->functions.begin(), kernel32->functions.end(), "GetModuleFileNameW") !=
              kernel32->functions.end());

        // Tests links no Vulkan loader library either (premake5.lua, VK-1832).
        CHECK(findDll(imports, kVulkanLoaderDll, false) == nullptr);
        CHECK(findDll(imports, kVulkanLoaderDll, true) == nullptr);

        SUBCASE("a malformed image is refused, never read past its end")
        {
            // Cut copies of Tests.exe, each refused at the first structure it cannot read. The headers fit in the
            // first 0x400 bytes and the import directory lies far beyond 0x1000 (.text comes first).
            const uint32_t ntOffset = static_cast<uint32_t>(static_cast<unsigned char>(bytes[0x3C])) |
                                      (static_cast<uint32_t>(static_cast<unsigned char>(bytes[0x3D])) << 8) |
                                      (static_cast<uint32_t>(static_cast<unsigned char>(bytes[0x3E])) << 16) |
                                      (static_cast<uint32_t>(static_cast<unsigned char>(bytes[0x3F])) << 24);
            REQUIRE(size_t{ntOffset} + 24 + 112 < 0x400);
            REQUIRE(bytes.size() > 0x1000);
            const std::string head = bytes.substr(0, 0x1000);

            struct Malformed
            {
                std::string image;
                const char* expectedError; // nullptr: any reason
            };
            std::vector<Malformed> images = {
                {"", "no MZ header"},
                {"M", "no MZ header"},
                {"MZ", "truncated DOS header"},
                {std::string(64, '\0'), "no MZ header"},
                {head.substr(0, 0x40), "no PE signature"},
                {head.substr(0, size_t{ntOffset} + 4), "truncated file header"},
                {head.substr(0, size_t{ntOffset} + 24), "not a PE32+ image"},
                {head.substr(0, size_t{ntOffset} + 24 + 112), "truncated section table"},
                {head.substr(0, 0x400), nullptr},
                {head, nullptr},
            };

            std::string farHeaders = head; // e_lfanew = 0xFFFFFFF0
            farHeaders[0x3C] = '\xF0';
            farHeaders[0x3D] = '\xFF';
            farHeaders[0x3E] = '\xFF';
            farHeaders[0x3F] = '\xFF';
            images.push_back({farHeaders, "no PE signature"});

            std::string notX64 = head;
            notX64[ntOffset + 4] = '\x4C'; // IMAGE_FILE_MACHINE_I386
            notX64[ntOffset + 5] = '\x01';
            images.push_back({notX64, "not an x64 image"});

            for (size_t i = 0; i < images.size(); ++i)
            {
                CAPTURE(i);
                const PeImports malformed = readPeImports(images[i].image);
                CHECK_FALSE(malformed.ok);
                CHECK(malformed.dlls.empty());
                CHECK_FALSE(malformed.error.empty());
                if (images[i].expectedError)
                    CHECK(malformed.error == images[i].expectedError);
            }
        }
    }

    TEST_CASE("the built Editor and Runtime import nothing from the Vulkan loader, and sl.interposer.dll at load time")
    {
        for (const char* app : {"Editor", "Runtime"})
        {
            CAPTURE(app);
            const fs::path exe = builtExe(app);
            if (!fs::exists(exe))
            {
                MESSAGE("skipped: " << exe.string() << " not found (build " << app << " in "
                                    << repo_scan::thisConfiguration() << ")");
                continue;
            }
            const PeImports imports = readPeImports(repo_scan::readFile(exe));
            REQUIRE_MESSAGE(imports.ok, exe.string() << " not read: " << imports.error);

            for (const bool delayLoad : {false, true})
            {
                const ImportedDll* loader = findDll(imports, kVulkanLoaderDll, delayLoad);
                CHECK_MESSAGE(loader == nullptr,
                              app << " imports " << (loader ? loader->functions.size() : 0) << " function(s) from "
                                  << kVulkanLoaderDll << (delayLoad ? " (delay-loaded)" : "") << ": "
                                  << (loader ? joined(loader->functions) : std::string())
                                  << " (rebuild " << app << "; every Vulkan call must start from "
                                  << "core::vulkanInstanceProcAddr, VK-1832)");
            }

            // At load time, not delay-loaded: core::vulkanInstanceProcAddr finds the interposer with GetModuleHandleW
            // in MainLoop's constructor, before anything calls into Streamline.
            const ImportedDll* interposer = findDll(imports, kInterposerDll, false);
            CHECK_MESSAGE(interposer != nullptr, app << " does not import " << kInterposerDll << " at load time");
            CHECK(findDll(imports, kInterposerDll, true) == nullptr);
        }
    }

    TEST_CASE("no build script links the Vulkan loader library, and only the imgui project drops the prototypes")
    {
        for (const char* script : {"premake5.lua", "plugins/plugin_sdk.lua", "tools/export_sdk.lua"})
        {
            CAPTURE(script);
            const std::string code = stripLuaComments(readRepoFile(script));
            CHECK(code.find("vulkan-1") == std::string::npos);
        }

        const std::string premake = withoutWhitespace(stripLuaComments(readRepoFile("premake5.lua")));
        const size_t imguiProject = premake.find("project\"imgui\"");
        REQUIRE(imguiProject != std::string::npos);
        const size_t nextProject = premake.find("project\"", imguiProject + 1);
        const std::string imguiBlock = premake.substr(imguiProject, nextProject == std::string::npos
                                                                        ? std::string::npos
                                                                        : nextProject - imguiProject);
        CHECK(countOccurrences(imguiBlock, "defines{\"IMGUI_IMPL_VULKAN_NO_PROTOTYPES\"}") == 1);
        CHECK(countOccurrences(premake, "IMGUI_IMPL_VULKAN_NO_PROTOTYPES") == 1);

        // Never in imconfig.h (imgui.h includes it in every engine and plugin TU), never uncommented in the backend's
        // header: a TU that includes imgui_impl_vulkan.h before the Vulkan headers would lose the Vulkan prototypes.
        CHECK(repo_scan::stripComments(readRepoFile("dependencies/imgui/imconfig.h"))
                  .find("IMGUI_IMPL_VULKAN_NO_PROTOTYPES") == std::string::npos);
        CHECK(compactSource("dependencies/imgui/backends/imgui_impl_vulkan.h")
                  .find("#defineIMGUI_IMPL_VULKAN_NO_PROTOTYPES") == std::string::npos);
    }

    TEST_CASE("Device, GLFW and Dear ImGui all start from core::vulkanInstanceProcAddr")
    {
        SUBCASE("VulkanLoader takes vkGetInstanceProcAddr from the interposer, once")
        {
            const std::string code = compactSource("VFEngine/graphics/core/VulkanLoader.cpp");
            CHECK(countOccurrences(code, "GetModuleHandleW(L\"sl.interposer.dll\")") == 1);
            CHECK(countOccurrences(code, "GetProcAddress(interposer,\"vkGetInstanceProcAddr\")") == 1);
            CHECK(countOccurrences(code, "staticconstPFN_vkGetInstanceProcAddrinstanceProcAddr="
                                         "resolveInstanceProcAddr();returninstanceProcAddr;") == 1);
            CHECK(code.find("LoadLibrary") == std::string::npos);
        }

        SUBCASE("Device::createInstance initialises the dispatcher from it and stops without a Vulkan runtime")
        {
            const std::string code = compactSource("VFEngine/graphics/core/Device.cpp");
            const size_t function = code.find("voidDevice::createInstance()");
            const size_t dispatcher = code.find("vulkanProcAddr=core::vulkanInstanceProcAddr();"
                                                "VULKAN_HPP_DEFAULT_DISPATCHER.init(vulkanProcAddr);"
                                                "if(!VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateInstance){");
            const size_t appInfo = code.find("vk::ApplicationInfoappInfo{");
            REQUIRE(function != std::string::npos);
            REQUIRE(dispatcher != std::string::npos);
            REQUIRE(appInfo != std::string::npos);
            CHECK(function < dispatcher);
            CHECK(dispatcher < appInfo);
            CHECK(code.find("GetModuleHandleW(") == std::string::npos);
            CHECK(code.find("getVulkanProcAddr") == std::string::npos);
        }

        SUBCASE("MainLoop hands it to GLFW, which installs it before glfwInit")
        {
            const std::string loop = compactSource("VFEngine/core/core/MainLoop.cpp");
            CHECK(loop.find("#include\"../../graphics/core/VulkanLoader.hpp\"") != std::string::npos);
            CHECK(countOccurrences(loop, "WindowController::init(core::vulkanInstanceProcAddr(),") == 1);

            const std::string window = compactSource("VFEngine/Window/window/Window.cpp");
            const size_t function =
                window.find("voidWindow::initWindow(PFN_vkGetInstanceProcAddrvulkanLoader,boolloadEditorIcon)");
            const size_t hook = window.find("glfwInitVulkanLoader(vulkanLoader);");
            const size_t init = window.find("glfwInit(");
            REQUIRE(function != std::string::npos);
            REQUIRE(hook != std::string::npos);
            REQUIRE(init != std::string::npos);
            CHECK(function < hook);
            CHECK(hook < init);
            CHECK(countOccurrences(window, "glfwInitVulkanLoader(") == 1);
        }

        SUBCASE("ImguiRender loads the backend's functions through the dispatcher before anything else")
        {
            const std::string code = compactSource("VFEngine/graphics/imguiPass/ImguiRender.cpp");
            const size_t deviceFirst = code.find("dispatcher.vkGetDeviceProcAddr(loader.device,name);");
            const size_t instanceNext = code.find("dispatcher.vkGetInstanceProcAddr(loader.instance,name);");
            const size_t function = code.find("voidImguiRender::init(){");
            const size_t load = code.find("ImGui_ImplVulkan_LoadFunctions(");
            const size_t context = code.find("ImGui::CreateContext()");
            const size_t init = code.find("ImGui_ImplVulkan_Init(");
            REQUIRE(deviceFirst != std::string::npos);
            REQUIRE(instanceNext != std::string::npos);
            REQUIRE(function != std::string::npos);
            REQUIRE(load != std::string::npos);
            REQUIRE(context != std::string::npos);
            REQUIRE(init != std::string::npos);

            CHECK(deviceFirst < instanceNext);
            CHECK(function < load);
            CHECK(load < context);
            CHECK(context < init);
            CHECK(countOccurrences(code, "if(!ImGui_ImplVulkan_LoadFunctions(kImguiVulkanApiVersion,"
                                         "&loadImguiVulkanFunction,&loader))") == 1);
            CHECK(countOccurrences(code, "initInfo.ApiVersion=kImguiVulkanApiVersion;") == 1);
            CHECK(countOccurrences(code, "if(!ImGui_ImplVulkan_Init(&initInfo))") == 1);
        }
    }

    TEST_CASE("no engine or plugin source turns multi-viewports on or names the Vulkan loader DLL")
    {
        // Multi-viewports would create extra swapchains through the interposer (DLSS-G supports one, Streamline 2.14's
        // Reflex tracks the last one), and the loader DLL is the interposer's business alone.
        const fs::path root = repoRoot();
        const std::string self = "VFEngine/tests/test_vulkan_imports.cpp"; // holds the needles as literals
        const std::vector<std::string> needles = {"ImGuiConfigFlags_ViewportsEnable", "UpdatePlatformWindows",
                                                  "RenderPlatformWindowsDefault", "\"vulkan-1.dll\""};

        std::vector<std::string> offenders;
        size_t scanned = 0;
        for (const char* top : {"VFEngine", "plugins"})
        {
            std::error_code ec;
            fs::recursive_directory_iterator it(root / top, fs::directory_options::skip_permission_denied, ec);
            REQUIRE_MESSAGE(!ec, "cannot scan " << (root / top).string() << ": " << ec.message());
            for (const fs::recursive_directory_iterator end; it != end; it.increment(ec))
            {
                if (ec)
                    break;
                if (!it->is_regular_file(ec) || !isCppSource(it->path()))
                    continue;

                // Lexical is enough for this self-exclusion: the iterator's paths all start with `root`.
                const std::string relative = it->path().lexically_relative(root).generic_string();
                if (relative == self)
                    continue;

                ++scanned;
                const std::string code = repo_scan::stripComments(repo_scan::readFile(it->path()));
                for (const std::string& needle : needles)
                {
                    if (code.find(needle) != std::string::npos)
                        offenders.push_back(relative + ": " + needle);
                }
            }
            CHECK_MESSAGE(!ec, "scan of " << top << " stopped early: " << ec.message());
        }

        CHECK(scanned > 1000u);
        std::string list;
        for (const std::string& offender : offenders)
            list += "\n  " + offender;
        CHECK_MESSAGE(offenders.empty(), "VK-1832 forbids these outside comments:" << list);
    }
}
