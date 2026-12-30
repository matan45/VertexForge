#include <doctest.h>

#include <resource/AtomicFileReplace.hpp>
#include <resource/AtomicFileWriter.hpp>
#include <resource/SharedReadStream.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

// VK-1903: an asset is written beside its target and swapped in when every byte arrived. Windows refuses to replace
// a file somebody holds open without FILE_SHARE_DELETE (std::ifstream), and MoveFileExW refuses it even with that
// flag, so the engine's streaming readers open with openSharedForRead and the swap falls back to a POSIX rename.

namespace
{
    namespace fs = std::filesystem;
    using resource::AtomicFileWriter;

    struct Folder
    {
        fs::path dir;

        explicit Folder(const wchar_t* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
        }
        ~Folder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;

        fs::path put(const char* name, std::string_view text) const
        {
            std::ofstream(dir / name, std::ios::binary) << text;
            return dir / name;
        }

        int temporaryFiles() const
        {
            int count = 0;
            for (const auto& entry : fs::directory_iterator(dir))
                count += entry.path().extension() == ".tmp" ? 1 : 0;
            return count;
        }
    };

    std::string textOf(std::istream& stream)
    {
        return {std::istreambuf_iterator<char>(stream), {}};
    }

    std::string textOf(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return textOf(file);
    }
}

TEST_SUITE("AtomicFileWriter")
{
    TEST_CASE("VK-1903: commit() replaces the target, and until then nobody sees the new bytes")
    {
        const Folder folder(L"VertexForge_VK1903_Commit_\x05d0\x00e9");
        const fs::path target = folder.put("rock.vfMesh", "old");

        AtomicFileWriter writer(target);
        REQUIRE(writer.isOpen());
        writer.stream() << "new";
        CHECK(textOf(target) == "old");
        CHECK(folder.temporaryFiles() == 1);
        CHECK(writer.commit());
        CHECK(writer.error().empty());
        CHECK(textOf(target) == "new");
        CHECK(folder.temporaryFiles() == 0);

        AtomicFileWriter fresh(folder.dir / "fresh.vfMesh");
        fresh.stream() << "first";
        CHECK(fresh.prepareCommit());
        CHECK_FALSE(fs::exists(folder.dir / "fresh.vfMesh"));
        CHECK(fresh.commit());
        CHECK(textOf(folder.dir / "fresh.vfMesh") == "first");
    }

    TEST_CASE("VK-1938: a replaced file keeps the spelling of its name, as when it is written in place")
    {
        const Folder folder(L"VertexForge_VK1938_Spelling_\x05d0");
        folder.put("rock.vfMesh", "old");

        AtomicFileWriter writer(folder.dir / "ROCK.vfmesh");
        writer.stream() << "new";
        CHECK(writer.commit());
        CHECK(std::distance(fs::directory_iterator(folder.dir), fs::directory_iterator()) == 1);
        CHECK(fs::directory_iterator(folder.dir)->path().filename() == "rock.vfMesh");
        CHECK(textOf(folder.dir / "rock.vfMesh") == "new");
    }

    TEST_CASE("VK-1903: an abandoned or failed write leaves the old file and no temporary one")
    {
        const Folder folder(L"VertexForge_VK1903_Abandon");
        const fs::path target = folder.put("rock.vfMesh", "old");
        {
            AtomicFileWriter writer(target);
            writer.stream() << "half";
        }
        CHECK(textOf(target) == "old");
        CHECK(folder.temporaryFiles() == 0);

        AtomicFileWriter writer(target);
        writer.stream() << "half";
        writer.stream().setstate(std::ios::badbit); // as a full disk leaves it
        CHECK_FALSE(writer.finish());
        CHECK_FALSE(writer.error().empty());
        CHECK_FALSE(writer.commit());
        CHECK(textOf(target) == "old");
        CHECK(folder.temporaryFiles() == 0);

        AtomicFileWriter nowhere(folder.dir / "missing" / "rock.vfMesh");
        CHECK_FALSE(nowhere.isOpen());
        CHECK_FALSE(nowhere.error().empty());
        nowhere.stream() << "lost"; // harmless
        CHECK_FALSE(nowhere.commit());
    }

    TEST_CASE("VK-1903: a target another program holds is reported and kept")
    {
        const Folder folder(L"VertexForge_VK1903_Held");
        const fs::path target = folder.put("rock.vfMesh", "old");
        std::ifstream reader(target, std::ios::binary);
        REQUIRE(reader.is_open());
        {
            AtomicFileWriter writer(target);
            writer.stream() << "new";
            CHECK_FALSE(writer.prepareCommit());
            CHECK(writer.error().find("in use") != std::string::npos);
        }
        CHECK(textOf(target) == "old");
        CHECK(folder.temporaryFiles() == 0);

        // A virus scanner or a thumbnail reader lets go again: commit() waits a moment.
        std::jthread closer([&reader]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            reader.close();
        });
        AtomicFileWriter patient(target);
        patient.stream() << "new";
        CHECK(patient.commit());
        CHECK(textOf(target) == "new");
    }

    TEST_CASE("VK-1903: a read-only target is refused")
    {
        const Folder folder(L"VertexForge_VK1903_ReadOnly");
        const fs::path target = folder.put("rock.vfMesh", "old");
        constexpr auto allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
        fs::permissions(target, allWrite, fs::perm_options::remove);
        AtomicFileWriter writer(target);
        writer.stream() << "new";
        CHECK_FALSE(writer.commit());
        CHECK_FALSE(writer.error().empty());
        CHECK(textOf(target) == "old");
        CHECK(folder.temporaryFiles() == 0);
        fs::permissions(target, allWrite, fs::perm_options::add);
    }

    TEST_CASE("VK-1938: writeFileAtomically() replaces the file or leaves it alone, and says why")
    {
        using namespace std::string_view_literals;
        const Folder folder(L"VertexForge_VK1938_OneCall");
        const fs::path target = folder.put("rock.vfMesh", "old");
        std::string error;
        CHECK(resource::writeFileAtomically(target, "a\0b\nc\r\n"sv, error));
        CHECK(error.empty());
        CHECK((textOf(target) == "a\0b\nc\r\n"sv));

        CHECK(resource::writeTextFileAtomically(target, "{\n  1\n}", error));
        CHECK(textOf(target) == "{\r\n  1\r\n}");
        std::ofstream(folder.dir / "text.json") << "{\n  1\n}"; // what these files were written with before
        CHECK(textOf(folder.dir / "text.json") == textOf(target));

        {
            std::ifstream reader(target, std::ios::binary);
            REQUIRE(reader.is_open());
            CHECK_FALSE(resource::writeFileAtomically(target, "new", error));
            CHECK_MESSAGE(error.find("rock.vfMesh") != std::string::npos, error);
        }
        CHECK(textOf(target) == "{\r\n  1\r\n}");
        CHECK(folder.temporaryFiles() == 0);

        error.clear();
        CHECK_FALSE(resource::writeTextFileAtomically(folder.dir / "missing" / "rock.vfMesh", "new", error));
        CHECK_FALSE(error.empty());
    }

    TEST_CASE("VK-1903: a file opened with openSharedForRead can be replaced, and the reader keeps the old bytes")
    {
        const Folder folder(L"VertexForge_VK1903_Shared");
        const fs::path target = folder.put("rock.vfMesh", "first");
        std::ifstream reader = resource::openSharedForRead(target.string());
        REQUIRE(reader.is_open());

        for (const char* text : {"second", "third"})
        {
            AtomicFileWriter writer(target);
            writer.stream() << text;
            CHECK(writer.prepareCommit());
            CHECK(writer.commit());
            CHECK(textOf(target) == text);
        }
        CHECK(textOf(reader) == "first");
        reader.clear();
        reader.seekg(2);
        CHECK(textOf(reader) == "rst");
        reader.close();

        // The older entry point takes the same way.
        reader = resource::openSharedForRead(target.string());
        const fs::path replacement = folder.put("replacement", "fourth");
        CHECK(resource::replaceFileAtomically(replacement, target));
        CHECK(textOf(target) == "fourth");
        CHECK(textOf(reader) == "third");
        reader.close();
    }

    TEST_CASE("VK-1903: two writers of one target do not share a temporary file")
    {
        const Folder folder(L"VertexForge_VK1903_Two");
        const fs::path target = folder.dir / "rock.vfMesh";
        AtomicFileWriter one(target);
        AtomicFileWriter two(folder.dir / "ROCK.VFMESH"); // the same file on Windows
        REQUIRE(one.isOpen());
        REQUIRE(two.isOpen());
        CHECK(folder.temporaryFiles() == 2);
        one.stream() << "one";
        two.stream() << "two";
        AtomicFileWriter moved(std::move(one));
        CHECK(moved.commit());
        CHECK(two.commit());
        CHECK(textOf(target) == "two");
        CHECK(folder.temporaryFiles() == 0);

        folder.put("rock.vfMesh.tmp", "left by a crash");
        AtomicFileWriter afterCrash(target);
        afterCrash.stream() << "new";
        CHECK(afterCrash.commit());
        CHECK(textOf(target) == "new");
        CHECK(folder.temporaryFiles() == 0);
    }

    // Until the swap the new bytes are only as safe as this file: a staged import waits for its other outputs.
    TEST_CASE("VK-1903: nobody else can write, delete or block the temporary file before the swap")
    {
        const Folder folder(L"VertexForge_VK1903_Exclusive");
        const fs::path target = folder.put("rock.vfMesh", "old");
        const fs::path temporary = folder.dir / "rock.vfMesh.tmp";
        AtomicFileWriter writer(target);
        writer.stream() << "new";
        for (const bool finished : {false, true})
        {
            CAPTURE(finished);
            if (finished)
                REQUIRE(writer.finish());
            REQUIRE(fs::exists(temporary));
            CHECK_FALSE(std::ofstream(temporary, std::ios::binary | std::ios::app).is_open());
            CHECK_FALSE(std::ifstream(temporary, std::ios::binary).is_open()); // would not let the file be renamed
            std::error_code ec;
            CHECK_FALSE(fs::remove(temporary, ec));
        }

        // An indexer that shares everything stops neither the flush nor the swap.
        std::ifstream indexer = resource::openSharedForRead(temporary.string());
        REQUIRE(indexer.is_open());
        CHECK(writer.prepareCommit());
        CHECK(writer.commit());
        CHECK(textOf(target) == "new");
        CHECK(textOf(indexer) == "new");
        indexer.close();
        CHECK(folder.temporaryFiles() == 0);
    }

    TEST_CASE("VK-1903: a temporary file another program has open is neither emptied nor deleted")
    {
        const Folder folder(L"VertexForge_VK1903_Foreign");
        const fs::path target = folder.put("rock.vfMesh", "old");
        const fs::path foreign = folder.put("rock.vfMesh.tmp", "of another editor");
        // Shares writing, so opening the same name used to succeed and empty it.
        std::fstream other(foreign, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(other.is_open());
        {
            AtomicFileWriter writer(target);
            REQUIRE(writer.isOpen());
            writer.stream() << "new";
            CHECK(writer.commit());
        }
        CHECK(textOf(target) == "new");
        CHECK(textOf(foreign) == "of another editor");
        other.close();
        fs::remove(foreign);

        fs::create_directory(foreign); // in nobody's use, and not ours
        AtomicFileWriter blocked(target);
        CHECK_FALSE(blocked.isOpen());
        CHECK(blocked.error().find("rock.vfMesh") != std::string::npos);
        CHECK_FALSE(blocked.commit());
        CHECK(fs::is_directory(foreign));
        CHECK(textOf(target) == "new");
    }

    TEST_CASE("VK-1903: openSharedForRead leaks no handle and never throws")
    {
        const Folder folder(L"VertexForge_VK1903_Handles");
        const fs::path target = folder.put("rock.vfMesh", "bytes");
        int opened = 0;
        for (int i = 0; i < 600; ++i) // the CRT has 512 stdio streams
        {
            std::ifstream reader = resource::openSharedForRead(target.string());
            opened += reader.is_open() ? 1 : 0;
            reader.close();
        }
        CHECK(opened == 600);
        for (int i = 0; i < 600; ++i) // nor does a writer, finished or abandoned
        {
            AtomicFileWriter writer(target);
            writer.stream() << i;
            opened += writer.isOpen() && (i % 2 == 0 || writer.finish()) ? 1 : 0;
        }
        CHECK(opened == 1200);
        CHECK(folder.temporaryFiles() == 0);
        CHECK(fs::remove(target));

        CHECK_FALSE(resource::openSharedForRead(target.string()).is_open());
        CHECK_FALSE(resource::openSharedForRead("not UTF-8: \xff\xfe").is_open());
    }

    TEST_CASE("VK-1903: a reader sees the old file or the new one, never none or a part")
    {
        const Folder folder(L"VertexForge_VK1903_Hammer");
        const fs::path target = folder.put("rock.vfMesh", std::string(20000, 'a'));
        std::atomic<bool> stop{false};
        std::atomic<int> wrong{0};
        std::thread reading([&]
        {
            while (!stop)
            {
                std::ifstream reader = resource::openSharedForRead(target.string());
                const std::string text = reader.is_open() ? textOf(reader) : std::string();
                reader.close();
                if (text.size() != 20000 || text.find_first_not_of(text[0]) != std::string::npos)
                    ++wrong;
            }
        });
        int committed = 0;
        for (int i = 0; i < 100; ++i)
        {
            AtomicFileWriter writer(target);
            writer.stream() << std::string(20000, static_cast<char>('a' + i % 26));
            committed += writer.commit() ? 1 : 0;
        }
        stop = true;
        reading.join();
        CHECK(committed == 100);
        CHECK(wrong == 0);
    }
}
