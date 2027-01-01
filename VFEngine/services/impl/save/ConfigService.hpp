#pragma once
#include "../../events/EventDispatcher.hpp"
#include "resource/JsonSettingsFile.hpp"
#include <nlohmann/json.hpp>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>

namespace services
{
    // The values belong to one config.json. Every access compares its path, so the project that opens next gets its own
    // values (VK-1971). A set changes the values at once; one background write follows.
    class ConfigService
    {
    private:
        std::filesystem::path stateFolder;
        bool handlersRegistered = false;

        mutable std::mutex configMutex; // guards the rest; configFile belongs to the writer while `writing`
        mutable std::condition_variable writerChanged;
        mutable nlohmann::json configData;
        mutable std::optional<std::string> loadedPath; // where configData came from; "" without a project
        mutable ::resource::JsonSettingsFile configFile;
        mutable bool dirty = false;   // configData holds a change that config.json does not
        mutable int finishing = 0;    // who waits for the writer: it does not pause then
        bool writing = false;
        std::future<void> writer;     // last: it joins before the members it uses go

    public:
        // The config lives in <stateFolder>/config.json.
        // - An absolute stateFolder is used as it is, with or without a project (VK-1726: the Runtime passes
        //   its per-user %LOCALAPPDATA%\<Publisher>\<Game>, or the game's own folder for a portable build;
        //   see launch/GameStateLocation.hpp).
        // - A relative one is under the project folder, the .vfproj's folder; empty means the project folder
        //   itself. The editor passes ".vertexforge" (launch::editorStateDirName), so Play-mode config stays
        //   out of the content browser and of exported games (VK-1684). Without a project nothing is stored.
        explicit ConfigService(std::filesystem::path stateFolder);
        // Unregisters the handlers when this instance registered them (they capture `this`), then finishes the writes.
        ~ConfigService();

        ConfigService(const ConfigService&) = delete;
        ConfigService& operator=(const ConfigService&) = delete;

        void registerEventHandlers(::events::EventDispatcher& dispatcher);

        void setInt(const std::string& key, int64_t value);
        int64_t getInt(const std::string& key, int64_t defaultValue) const;

        void setFloat(const std::string& key, double value);
        double getFloat(const std::string& key, double defaultValue) const;

        void setString(const std::string& key, const std::string& value);
        std::string getString(const std::string& key, const std::string& defaultValue) const;

        void setBool(const std::string& key, bool value);
        bool getBool(const std::string& key, bool defaultValue) const;

        // Waits until config.json holds every value set so far, or its write failed. A failed write is tried again by
        // the next set.
        void finishWrites() const;

    private:
        void set(const std::string& key, nlohmann::json value);
        // Locks the values of the file that applies now, and loads it when it is another one than before.
        std::unique_lock<std::mutex> openConfig() const;
        void waitForWriter(std::unique_lock<std::mutex>& lock) const;
        void writeChanges();
        std::string getConfigPath() const;
    };
}
