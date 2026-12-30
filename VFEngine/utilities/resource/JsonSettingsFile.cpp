#include "JsonSettingsFile.hpp"

#include "AtomicFileWriter.hpp"

#include <exception>
#include <fstream>
#include <string>
#include <system_error>

namespace resource
{
    namespace
    {
        // config.unreadable.json, or config.unreadable.2.json and so on when an earlier copy is there.
        std::filesystem::path freeCopyPathOf(const std::filesystem::path& path)
        {
            for (int number = 1;; ++number)
            {
                const std::string suffix = number == 1 ? "" : "." + std::to_string(number);
                std::filesystem::path copy =
                    path.parent_path() / (path.stem().string() + ".unreadable" + suffix + path.extension().string());
                std::error_code ec;
                if (!std::filesystem::exists(copy, ec))
                    return copy;
            }
        }
    }

    nlohmann::json JsonSettingsFile::load(const std::filesystem::path& path, std::string& error)
    {
        error.clear();
        unreadable = false;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) && !ec)
            return nlohmann::json::object();

        std::string reason = "it cannot be opened";
        if (std::ifstream file(path); file.is_open())
        {
            try
            {
                nlohmann::json config;
                file >> config;
                return config;
            }
            catch (const std::exception& e)
            {
                reason = e.what();
            }
        }

        unreadable = true;
        error = "'" + path.string() + "' could not be read, so the defaults apply: " + reason +
                ". The next save keeps it as '" + freeCopyPathOf(path).string() + "'";
        return nlohmann::json::object();
    }

    bool JsonSettingsFile::save(const std::filesystem::path& path, std::string_view text, std::string& error)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec); // the write says what is wrong

        if (unreadable)
        {
            const std::filesystem::path copy = freeCopyPathOf(path);
            std::filesystem::copy_file(path, copy, ec);
            if (ec && ec != std::errc::no_such_file_or_directory)
            {
                error = "'" + path.string() + "' could not be read before, and it cannot be copied to '" +
                        copy.string() + "': " + ec.message();
                return false;
            }
        }

        if (!writeTextFileAtomically(path, text, error))
            return false;
        unreadable = false;
        return true;
    }
}
