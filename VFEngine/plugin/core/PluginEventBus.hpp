#pragma once
#include "events/EventTypes.hpp"
#include <nlohmann/json.hpp>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include <shared_mutex>
#include <atomic>

namespace plugin
{
    class PluginEventBus
    {
    public:
        static PluginEventBus& instance();

        // VK-1855: bus tokens have the same type as EventDispatcher tokens, whose ids count up from 1. The top bit
        // gives bus ids a range of their own, so a bus token can never name an engine subscription.
        static constexpr uint64_t tokenIdBit = uint64_t{1} << 63;

        static constexpr bool isBusToken(const events::SubscriptionToken& token)
        {
            return (token.id & tokenIdBit) != 0;
        }

        events::SubscriptionToken subscribe(const std::string& eventName,
                                             std::function<void(const nlohmann::json&)> handler);

        void unsubscribe(events::SubscriptionToken token);

        // A handler that throws is logged and skipped; the other subscribers still get the event.
        void publish(const std::string& eventName, const nlohmann::json& data);

    private:
        PluginEventBus() = default;

        struct Subscriber
        {
            events::SubscriptionToken token;
            std::function<void(const nlohmann::json&)> handler;
        };

        mutable std::shared_mutex mutex;
        std::unordered_map<std::string, std::vector<Subscriber>> subscribers;
        std::unordered_map<uint64_t, std::string> tokenToEvent; // reverse index
        std::atomic<uint64_t> nextTokenId{tokenIdBit | 1};
    };
}
