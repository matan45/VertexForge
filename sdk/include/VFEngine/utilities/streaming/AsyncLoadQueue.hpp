#pragma once

#include <functional>
#include <future>
#include <unordered_map>
#include <utility>
#include <vector>

namespace streaming
{
    // Keyed in-flight async load tracking, shared by sector and terrain streaming.
    // Single-threaded by design: launch/poll/forget from the owning update loop.
    template <typename Key, typename Result, typename Hash = std::hash<Key>>
    class AsyncLoadQueue
    {
    public:
        [[nodiscard]] bool contains(const Key& key) const { return pending.contains(key); }
        [[nodiscard]] size_t size() const { return pending.size(); }
        [[nodiscard]] bool empty() const { return pending.empty(); }

        // Track an in-flight load. Returns false (and drops nothing) if a load
        // for this key is already pending.
        bool launch(const Key& key, std::future<Result> future)
        {
            if (pending.contains(key))
                return false;
            pending.emplace(key, std::move(future));
            return true;
        }

        // Drops a pending load, so its key can be launched again at once. Only for a promise's future: the
        // destructor of one from std::async waits for the task.
        void forget(const Key& key) { pending.erase(key); }

        // Invoke onReady(key, result) for every completed load and remove completed entries.
        // Safe to call every frame.
        template <typename Fn>
        void poll(Fn&& onReady)
        {
            auto it = pending.begin();
            while (it != pending.end())
            {
                if (it->second.wait_for(std::chrono::seconds(0)) !=
                    std::future_status::ready)
                {
                    ++it;
                    continue;
                }

                Result result = it->second.get();
                Key key = it->first;
                it = pending.erase(it);
                onReady(key, std::move(result));
            }
        }

        // Block until every in-flight load completes, discarding all results.
        void drain()
        {
            for (auto& [key, future] : pending)
            {
                if (future.valid())
                    future.get();
            }
            pending.clear();
        }

    private:
        std::unordered_map<Key, std::future<Result>, Hash> pending;
    };

} // namespace streaming
