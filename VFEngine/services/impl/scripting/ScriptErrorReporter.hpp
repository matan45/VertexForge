#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace services
{
    // The script hooks whose errors ScriptingServiceImpl reports itself (VK-1835).
    enum class ScriptHook
    {
        Enable,
        Update,
        FixedUpdate,
        LateUpdate,
        Disable
    };

    // "onEnable", "onUpdate", "onFixedUpdate", "onLateUpdate", "onDisable".
    std::string_view scriptHookName(ScriptHook hook);

    // VK-1835: a script that throws in a per-frame hook throws again every frame. The reporter logs the first error of
    // each (instance, hook), then only a count at 10, 100, 1000, ... repeats, and the repeats not yet counted in the log
    // when the message changes, when the instance is forgotten, or on flush().
    class ScriptErrorReporter
    {
    public:
        void report(uint64_t instanceId, ScriptHook hook, std::string_view scriptPath, std::string_view entityName,
                    std::string_view message);

        // Logs this instance's uncounted repeats and drops its entries, so a later instance with the same id starts fresh.
        void forget(uint64_t instanceId);

        // Logs every uncounted repeat and drops every entry. Call it before the provider unloads all scripts: instance
        // ids start again at 1 after that.
        void flush();

    private:
        struct Entry
        {
            // Copies: the script may have destroyed its own entity.
            std::string scriptPath;
            std::string entityName;
            std::string message;
            uint64_t count = 0;
            uint64_t loggedCount = 0;
        };

        static void logRepeats(ScriptHook hook, const Entry& entry);

        std::mutex mutex;
        std::map<std::pair<uint64_t, ScriptHook>, Entry> entries;
    };
}
