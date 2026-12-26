#include "EditorSettingsFile.hpp"
#include "config/EditorPreferencesSerializer.hpp"
#include "resource/AtomicFileWriter.hpp"
#include "resource/SharedReadStream.hpp"
#include <exception>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace services
{
    using json = nlohmann::json;

    namespace
    {
        // Every byte, or nullopt. Shared, so another editor can replace the file meanwhile.
        std::optional<std::string> readBytes(const std::filesystem::path& path)
        {
            std::ifstream file = ::resource::openSharedForRead(path.string());
            if (!file.is_open())
            {
                return std::nullopt;
            }

            std::optional<std::string> bytes;
            file.seekg(0, std::ios::end);
            if (const std::streamoff size = file.tellg(); size >= 0)
            {
                bytes.emplace(static_cast<std::size_t>(size), '\0');
                file.seekg(0);
                file.read(bytes->data(), size);
                if (file.gcount() != size)
                {
                    bytes.reset();
                }
            }
            file.close(); // does not close by itself
            return bytes;
        }

        // Throws when the text is not a settings file.
        config::EditorPreferences parseSettings(const std::string& text)
        {
            const json root = json::parse(text);
            if (!root.is_object())
            {
                throw std::runtime_error("the file does not hold a JSON object");
            }

            // from_json skips a section of a wrong type, and the next save would then drop it.
            const json known = config::EditorPreferences::createDefault();
            for (const auto& [name, section] : known.items())
            {
                if (const auto stored = root.find(name); stored != root.end() && !stored->is_object())
                {
                    throw std::runtime_error("'" + name + "' is not a JSON object");
                }
            }
            return root.get<config::EditorPreferences>();
        }

        // Empty when every byte is on the disk.
        std::string writeBytes(const std::filesystem::path& path, const std::string& bytes)
        {
            ::resource::AtomicFileWriter writer(path);
            writer.stream() << bytes;
            return writer.commit() ? std::string{} : writer.error();
        }
    }

    EditorSettingsFile::EditorSettingsFile(std::filesystem::path path)
        : filePath(std::move(path)), blocked(filePath.empty())
    {
    }

    std::filesystem::path EditorSettingsFile::invalidCopy() const
    {
        std::filesystem::path copy = filePath;
        copy += ".invalid";
        return copy;
    }

    EditorSettingsLoad EditorSettingsFile::load()
    {
        using Outcome = EditorSettingsLoad::Outcome;

        EditorSettingsLoad result;
        result.settings = config::EditorPreferences::createDefault();

        std::error_code unknown; // set when it cannot be told whether the file exists
        if (filePath.empty() || (!std::filesystem::exists(filePath, unknown) && !unknown))
        {
            return result;
        }

        const std::optional<std::string> bytes = readBytes(filePath);
        if (!bytes)
        {
            blocked = true;
            result.outcome = Outcome::Unreadable;
            result.problem = "cannot read '" + filePath.string() + "', using the default preferences";
            return result;
        }

        try
        {
            result.settings = parseSettings(*bytes);
            result.outcome = Outcome::Loaded;
        }
        catch (const std::exception& e)
        {
            result.outcome = Outcome::Invalid;
            result.problem = "'" + filePath.string() + "' is not valid (" + e.what() +
                "), using the default preferences. ";

            const std::string copyError = writeBytes(invalidCopy(), *bytes);
            blocked = !copyError.empty();
            result.problem += blocked ? "It could not be copied: " + copyError
                                      : "Its content was kept in '" + invalidCopy().string() + "'";
        }
        return result;
    }

    std::string EditorSettingsFile::save(const config::EditorPreferences& settings) const
    {
        if (blocked)
        {
            return {};
        }

        try
        {
            // Before anything is written: dump() throws on a string that is not UTF-8.
            const std::string text = json(settings).dump(2);
            std::filesystem::create_directories(filePath.parent_path());
            return writeBytes(filePath, text);
        }
        catch (const std::exception& e)
        {
            return "cannot write '" + filePath.string() + "': " + e.what();
        }
    }
}
