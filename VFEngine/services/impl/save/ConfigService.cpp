#include "ConfigService.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/save/ConfigEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "print/Log.hpp"
#include <chrono>
#include <exception>
#include <filesystem>
#include <system_error>
#include <utility>

namespace services
{
    using json = nlohmann::json;
    namespace fs = std::filesystem;

    namespace
    {
        // A game that sets values every frame writes its file this often.
        constexpr std::chrono::milliseconds pauseBetweenWrites{250};
    }

    ConfigService::ConfigService(std::filesystem::path stateFolder)
        : stateFolder(std::move(stateFolder))
    {
        configData = json::object();
    }

    ConfigService::~ConfigService()
    {
        // The dispatcher keys handlers by type: an instance that never registered must not remove another one's.
        if (handlersRegistered)
        {
            auto& dispatcher = ::events::EventDispatcher::instance();
            dispatcher.unregisterCommandHandler<::events::save::SetConfigIntCommand>();
            dispatcher.unregisterQueryHandler<::events::save::GetConfigIntQuery>();
            dispatcher.unregisterCommandHandler<::events::save::SetConfigFloatCommand>();
            dispatcher.unregisterQueryHandler<::events::save::GetConfigFloatQuery>();
            dispatcher.unregisterCommandHandler<::events::save::SetConfigStringCommand>();
            dispatcher.unregisterQueryHandler<::events::save::GetConfigStringQuery>();
            dispatcher.unregisterCommandHandler<::events::save::SetConfigBoolCommand>();
            dispatcher.unregisterQueryHandler<::events::save::GetConfigBoolQuery>();
        }
        finishWrites();
    }

    void ConfigService::registerEventHandlers(::events::EventDispatcher& dispatcher)
    {
        handlersRegistered = true;

        dispatcher.registerCommandHandler<::events::save::SetConfigIntCommand>(
            [this](const ::events::save::SetConfigIntCommand& cmd)
            {
                setInt(cmd.key, cmd.value);
                return true;
            });

        dispatcher.registerQueryHandler<::events::save::GetConfigIntQuery>(
            [this](const ::events::save::GetConfigIntQuery& q)
            {
                return getInt(q.key, q.defaultValue);
            });

        dispatcher.registerCommandHandler<::events::save::SetConfigFloatCommand>(
            [this](const ::events::save::SetConfigFloatCommand& cmd)
            {
                setFloat(cmd.key, cmd.value);
                return true;
            });

        dispatcher.registerQueryHandler<::events::save::GetConfigFloatQuery>(
            [this](const ::events::save::GetConfigFloatQuery& q)
            {
                return getFloat(q.key, q.defaultValue);
            });

        dispatcher.registerCommandHandler<::events::save::SetConfigStringCommand>(
            [this](const ::events::save::SetConfigStringCommand& cmd)
            {
                setString(cmd.key, cmd.value);
                return true;
            });

        dispatcher.registerQueryHandler<::events::save::GetConfigStringQuery>(
            [this](const ::events::save::GetConfigStringQuery& q)
            {
                return getString(q.key, q.defaultValue);
            });

        dispatcher.registerCommandHandler<::events::save::SetConfigBoolCommand>(
            [this](const ::events::save::SetConfigBoolCommand& cmd)
            {
                setBool(cmd.key, cmd.value);
                return true;
            });

        dispatcher.registerQueryHandler<::events::save::GetConfigBoolQuery>(
            [this](const ::events::save::GetConfigBoolQuery& q)
            {
                return getBool(q.key, q.defaultValue);
            });
    }

    void ConfigService::setInt(const std::string& key, int64_t value)
    {
        set(key, value);
    }

    int64_t ConfigService::getInt(const std::string& key, int64_t defaultValue) const
    {
        const std::unique_lock<std::mutex> lock = openConfig();
        if (configData.contains(key) && configData[key].is_number_integer())
        {
            return configData[key].get<int64_t>();
        }
        return defaultValue;
    }

    void ConfigService::setFloat(const std::string& key, double value)
    {
        set(key, value);
    }

    double ConfigService::getFloat(const std::string& key, double defaultValue) const
    {
        const std::unique_lock<std::mutex> lock = openConfig();
        // is_number_float() matches only float JSON values, not integers
        if (configData.contains(key) && configData[key].is_number_float())
        {
            return configData[key].get<double>();
        }
        return defaultValue;
    }

    void ConfigService::setString(const std::string& key, const std::string& value)
    {
        set(key, value);
    }

    std::string ConfigService::getString(const std::string& key, const std::string& defaultValue) const
    {
        const std::unique_lock<std::mutex> lock = openConfig();
        if (configData.contains(key) && configData[key].is_string())
        {
            return configData[key].get<std::string>();
        }
        return defaultValue;
    }

    void ConfigService::setBool(const std::string& key, bool value)
    {
        set(key, value);
    }

    bool ConfigService::getBool(const std::string& key, bool defaultValue) const
    {
        const std::unique_lock<std::mutex> lock = openConfig();
        if (configData.contains(key) && configData[key].is_boolean())
        {
            return configData[key].get<bool>();
        }
        return defaultValue;
    }

    void ConfigService::set(const std::string& key, json value)
    {
        const std::unique_lock<std::mutex> lock = openConfig();
        // json(1) == json(1.0), but getInt and getFloat tell them apart.
        const auto old = configData.find(key);
        if (!dirty && old != configData.end() && old->is_number_float() == value.is_number_float() && *old == value)
        {
            return;
        }

        configData[key] = std::move(value);
        if (loadedPath->empty()) return;
        dirty = true;
        if (writing) return;

        writing = true;
        try
        {
            // The writer before this one gave up the lock for good when it cleared `writing`, so joining it is short.
            writer = std::async(std::launch::async, [this] { writeChanges(); });
        }
        catch (const std::system_error& e)
        {
            writing = false;
            vfLogError("[ConfigService] Config not saved, no thread could be started: {}", e.what());
        }
    }

    std::unique_lock<std::mutex> ConfigService::openConfig() const
    {
        std::optional<std::string> path;
        try
        {
            path = getConfigPath(); // before the lock: it runs a handler of another service
        }
        catch (const std::exception&)
        {
            // No project service, as while the editor closes: the loaded values stay.
        }

        std::unique_lock<std::mutex> lock(configMutex);
        if (!path) path = loadedPath.value_or("");
        if (loadedPath == path) return lock;

        waitForWriter(lock);
        if (loadedPath == path) return lock;

        configData = json::object();
        dirty = false;
        loadedPath = path;
        if (path->empty()) return lock;

        std::string error;
        configData = configFile.load(*path, error);
        if (!configData.is_object()) configData = json::object();
        if (!error.empty())
        {
            vfLogError("[ConfigService] {}", error);
        }
        return lock;
    }

    void ConfigService::finishWrites() const
    {
        std::unique_lock<std::mutex> lock(configMutex);
        waitForWriter(lock);
    }

    void ConfigService::waitForWriter(std::unique_lock<std::mutex>& lock) const
    {
        ++finishing;
        writerChanged.notify_all();
        writerChanged.wait(lock, [this] { return !writing; });
        --finishing;
    }

    void ConfigService::writeChanges()
    {
        std::unique_lock<std::mutex> lock(configMutex);
        while (dirty)
        {
            dirty = false;
            bool saved = false;
            std::string error;
            try
            {
                const std::string path = *loadedPath;
                const std::string text = configData.dump(2);
                lock.unlock();
                saved = configFile.save(path, text, error);
            }
            catch (const std::exception& e)
            {
                error = e.what();
            }

            if (!lock.owns_lock()) lock.lock();
            if (!saved)
            {
                dirty = true;
                vfLogError("[ConfigService] Config not saved: {}", error);
                break;
            }
            writerChanged.wait_for(lock, pauseBetweenWrites, [this] { return finishing > 0; });
        }
        writing = false;
        writerChanged.notify_all();
    }

    std::string ConfigService::getConfigPath() const
    {
        // VK-1726: an absolute state folder (the Runtime's) holds config.json whether a project is open or not.
        if (stateFolder.is_absolute())
        {
            return (stateFolder / "config.json").string();
        }

        auto& dispatcher = ::events::EventDispatcher::instance();
        ::events::project::GetProjectPathQuery pathQuery;
        auto projectPath = dispatcher.query(pathQuery);

        if (projectPath.has_value() && !projectPath->empty())
        {
            // The query answers the .vfproj FILE path (as AssetDatabase reads it): config.json lives
            // in its folder, under stateFolder.
            fs::path folder = fs::path(*projectPath).parent_path();
            if (!stateFolder.empty())
            {
                folder /= stateFolder;
            }
            return (folder / "config.json").string();
        }
        return "";
    }
}
