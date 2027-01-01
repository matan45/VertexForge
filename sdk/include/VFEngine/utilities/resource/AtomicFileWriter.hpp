#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace resource
{
    // Writes a file beside its target and swaps it in only when every byte arrived, so a failed or abandoned
    // write leaves the previous file as it was. Destroying the writer without commit() deletes the new bytes.
    class AtomicFileWriter
    {
    public:
        // Opens "<target>.tmp", or "<target>.2.tmp" ... when that one is in use: by another writer of this target,
        // in this process or another, or by any other program.
        explicit AtomicFileWriter(std::filesystem::path target);
        ~AtomicFileWriter();

        AtomicFileWriter(const AtomicFileWriter&) = delete;
        AtomicFileWriter& operator=(const AtomicFileWriter&) = delete;
        AtomicFileWriter(AtomicFileWriter&& other) noexcept;
        AtomicFileWriter& operator=(AtomicFileWriter&& other) noexcept;

        // False when the temporary file could not be created: error() says why.
        bool isOpen() const { return output.is_open(); }
        std::ofstream& stream() { return output; }
        // Writes every "\n" as "\r\n", like a std::ofstream in text mode: the authored JSON files have always had
        // these line ends.
        void writeText(std::string_view text);

        // Closes the stream and checks that everything was written.
        // False: error() is set, the new bytes are gone and the target is untouched.
        bool finish();

        // finish(), then forces the bytes to the disk and waits up to a second for a program that holds the target
        // open. Nothing is replaced yet: this lets a caller with several files find the one that would fail before
        // it swaps the first.
        bool prepareCommit();

        // prepareCommit(), then replaces the target. Fails like finish().
        bool commit();

        const std::filesystem::path& target() const { return targetPath; }
        const std::string& error() const { return errorText; }

    private:
        bool fail(std::string text);
        void discard();

        std::ofstream output;
        std::filesystem::path targetPath;
        std::string errorText;
        // The HANDLE of the temporary file, or nullptr. Open until the swap, also after finish(): it lets nobody else
        // write to the file, delete it or open it in a way that blocks the swap.
        void* file = nullptr;
        bool finished = false;
        bool flushed = false;
    };

    // For a caller that has the whole file in memory. False: `error` says why, and the target is as it was.
    [[nodiscard]] bool writeFileAtomically(const std::filesystem::path& target, std::string_view bytes,
                                           std::string& error);

    // The same with AtomicFileWriter::writeText.
    [[nodiscard]] bool writeTextFileAtomically(const std::filesystem::path& target, std::string_view text,
                                               std::string& error);
}
