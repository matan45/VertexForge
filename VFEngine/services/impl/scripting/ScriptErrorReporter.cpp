#include "print/Log.hpp"
#include "ScriptErrorReporter.hpp"

namespace services
{
    namespace
    {
        // 10, 100, 1000, ...: the repeat counts that are logged.
        bool isLoggedRepeatCount(uint64_t count)
        {
            if (count < 10)
            {
                return false;
            }
            while (count % 10 == 0)
            {
                count /= 10;
            }
            return count == 1;
        }
    }

    std::string_view scriptHookName(ScriptHook hook)
    {
        switch (hook)
        {
        case ScriptHook::Enable:
            return "onEnable";
        case ScriptHook::Update:
            return "onUpdate";
        case ScriptHook::FixedUpdate:
            return "onFixedUpdate";
        case ScriptHook::LateUpdate:
            return "onLateUpdate";
        case ScriptHook::Disable:
            return "onDisable";
        }
        return "unknown hook";
    }

    void ScriptErrorReporter::report(uint64_t instanceId, ScriptHook hook, std::string_view scriptPath,
                                     std::string_view entityName, std::string_view message)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto [it, inserted] = entries.try_emplace(std::make_pair(instanceId, hook));
        Entry& entry = it->second;

        if (!inserted && entry.message == message)
        {
            ++entry.count;
            if (isLoggedRepeatCount(entry.count))
            {
                vfLogScriptError("[Script] '{}' on '{}' threw in {} {} times: {}", entry.scriptPath, entry.entityName,
                                 scriptHookName(hook), entry.count, entry.message);
                entry.loggedCount = entry.count;
            }
            return;
        }

        // A new error, or a different one from this hook: the old one's uncounted repeats go first.
        if (!inserted)
        {
            logRepeats(hook, entry);
        }

        entry.scriptPath.assign(scriptPath);
        entry.entityName.assign(entityName);
        entry.message.assign(message);
        entry.count = 1;
        entry.loggedCount = 1;
        vfLogScriptError("[Script] '{}' on '{}' threw in {}: {}", entry.scriptPath, entry.entityName,
                         scriptHookName(hook), entry.message);
    }

    void ScriptErrorReporter::forget(uint64_t instanceId)
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
        {
            if (it->first.first == instanceId)
            {
                logRepeats(it->first.second, it->second);
                it = entries.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void ScriptErrorReporter::flush()
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& [key, entry] : entries)
        {
            logRepeats(key.second, entry);
        }
        entries.clear();
    }

    void ScriptErrorReporter::logRepeats(ScriptHook hook, const Entry& entry)
    {
        if (entry.count > entry.loggedCount)
        {
            const uint64_t repeats = entry.count - entry.loggedCount;
            vfLogScriptError("[Script] '{}' on '{}' threw in {}: repeated {} more time{}: {}", entry.scriptPath,
                             entry.entityName, scriptHookName(hook), repeats, repeats == 1 ? "" : "s", entry.message);
        }
    }
}
