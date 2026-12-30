#include <doctest.h>

#include "core/PluginEventBus.hpp"
#include "events/EventDispatcher.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1855: plugin event-bus tokens and EventDispatcher tokens share one type, and both counters started at 1. A bus
// token wrapped in PluginContext::managedSubscribe reached EventDispatcher::unsubscribe at cleanup and removed an
// unrelated engine subscription. Bus ids now have the top bit set, and managedSubscribe ignores them.

namespace
{
    struct TokenProbeNotification : events::INotification
    {
        std::string_view getName() const override { return "TokenProbeNotification"; }
    };

    std::string withoutSpaces(const std::string& code)
    {
        std::string out;
        for (const char c : code)
        {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                out += c;
        }
        return out;
    }

    std::string compactSource(const std::filesystem::path& path)
    {
        return withoutSpaces(repo_scan::stripComments(repo_scan::readFile(path)));
    }
}

TEST_SUITE("PluginEventChannel")
{
    TEST_CASE("plugin event channel: a bus token never equals an EventDispatcher token")
    {
        auto& bus = plugin::PluginEventBus::instance();
        auto& dispatcher = events::EventDispatcher::instance();

        const auto busToken = bus.subscribe("test.vk1855.range", [](const nlohmann::json&) {});
        const auto engineToken = dispatcher.subscribe<TokenProbeNotification>([](const TokenProbeNotification&) {});

        CHECK(busToken.isValid());
        CHECK(engineToken.isValid());
        CHECK(plugin::PluginEventBus::isBusToken(busToken));
        CHECK_FALSE(plugin::PluginEventBus::isBusToken(engineToken));
        CHECK_FALSE(plugin::PluginEventBus::isBusToken(events::SubscriptionToken{}));
        CHECK(busToken.id != engineToken.id);

        bus.unsubscribe(busToken);
        dispatcher.unsubscribe(engineToken);
    }

    TEST_CASE("plugin event channel: unsubscribing a bus token from the EventDispatcher removes nothing")
    {
        auto& bus = plugin::PluginEventBus::instance();
        auto& dispatcher = events::EventDispatcher::instance();

        int engineCalls = 0;
        const auto engineToken = dispatcher.subscribe<TokenProbeNotification>(
            [&engineCalls](const TokenProbeNotification&) { ++engineCalls; });

        // The same count without the top bit is the engine token's id: exactly the old collision.
        const events::SubscriptionToken colliding{engineToken.id | plugin::PluginEventBus::tokenIdBit};
        CHECK(plugin::PluginEventBus::isBusToken(colliding));
        dispatcher.unsubscribe(colliding);

        const auto busToken = bus.subscribe("test.vk1855.foreign", [](const nlohmann::json&) {});
        dispatcher.unsubscribe(busToken);

        dispatcher.publish(TokenProbeNotification{});
        CHECK(engineCalls == 1);

        bus.unsubscribe(busToken);
        dispatcher.unsubscribe(engineToken);
    }

    TEST_CASE("plugin event channel: unsubscribe removes only the token's own handler")
    {
        auto& bus = plugin::PluginEventBus::instance();
        int first = 0;
        int second = 0;
        const auto firstToken = bus.subscribe("test.vk1855.remove", [&first](const nlohmann::json&) { ++first; });
        const auto secondToken = bus.subscribe("test.vk1855.remove", [&second](const nlohmann::json&) { ++second; });
        CHECK(firstToken.id != secondToken.id);

        bus.publish("test.vk1855.remove", nlohmann::json::object());
        bus.unsubscribe(firstToken);
        bus.publish("test.vk1855.remove", nlohmann::json::object());

        CHECK(first == 1);
        CHECK(second == 2);
        bus.unsubscribe(secondToken);
    }

    TEST_CASE("plugin event channel: a throwing handler does not stop the others or reach the publisher")
    {
        auto& bus = plugin::PluginEventBus::instance();
        int before = 0;
        int after = 0;
        const auto beforeToken = bus.subscribe("test.vk1855.throw", [&before](const nlohmann::json&) { ++before; });
        const auto throwToken = bus.subscribe("test.vk1855.throw", [](const nlohmann::json&) {
            throw std::runtime_error("handler failure");
        });
        const auto afterToken = bus.subscribe("test.vk1855.throw", [&after](const nlohmann::json&) { ++after; });

        CHECK_NOTHROW(bus.publish("test.vk1855.throw", nlohmann::json::object()));
        CHECK(before == 1);
        CHECK(after == 1);

        bus.unsubscribe(beforeToken);
        bus.unsubscribe(throwToken);
        bus.unsubscribe(afterToken);
    }

    TEST_CASE("plugin event channel: managedSubscribe checks for bus tokens and no plugin wraps one")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        // PluginContextImpl needs ImGui windows and importers, so its guard is pinned as source text.
        const std::string context = compactSource(*root / "VFEngine/plugin/core/PluginContextImpl.cpp");
        const size_t function = context.find("PluginContextImpl::managedSubscribe(");
        REQUIRE(function != std::string::npos);
        const size_t guard = context.find("if(PluginEventBus::isBusToken(token))", function);
        const size_t tracked = context.find("managedSubscriptions.push_back(token);", function);
        REQUIRE(guard != std::string::npos);
        REQUIRE(tracked != std::string::npos);
        CHECK(guard < tracked);

        for (const auto& entry : std::filesystem::recursive_directory_iterator(*root / "plugins"))
        {
            const std::string extension = entry.path().extension().string();
            if (!entry.is_regular_file() || (extension != ".cpp" && extension != ".hpp"))
                continue;
            const std::string file = entry.path().generic_string();
            CAPTURE(file);
            CHECK(compactSource(entry.path()).find("managedSubscribe(ctx->subscribeEvent(") == std::string::npos);
        }
    }

    // std::ofstream empties the old file before the first byte of the new one is written.
    TEST_CASE("VK-1938: no plugin writes a file in place, and neither does the engine for it")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        int scanned = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(*root / "plugins"))
        {
            const std::string extension = entry.path().extension().string();
            if (!entry.is_regular_file() || (extension != ".cpp" && extension != ".hpp"))
                continue;
            const std::string file = entry.path().generic_string();
            CAPTURE(file);
            CHECK(compactSource(entry.path()).find("ofstream") == std::string::npos);
            ++scanned;
        }
        CHECK(scanned > 10);

        const std::string context = compactSource(*root / "VFEngine/plugin/core/PluginContextImpl.cpp");
        CHECK(context.find("ofstream") == std::string::npos);
        CHECK(context.find("::resource::writeFileAtomically(") != std::string::npos);
        CHECK(context.find("configFile.save(configPath,") != std::string::npos); // test_json_settings_file
        CHECK(context.find("configFile.load(") != std::string::npos);
    }
}
