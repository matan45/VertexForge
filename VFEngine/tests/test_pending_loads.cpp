#include <doctest.h>
#include <resource/PendingLoads.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

// VK-1939, VK-1942: who waits for a load in flight, and how each of them gets an answer.
namespace
{
    using Load = resource::PendingLoad<int>;
    using Loads = resource::PendingLoadMap<std::string, int>;
    using Delivery = resource::LoadDelivery<std::string, int, std::hash<std::string>>;
    using Result = std::future<std::shared_ptr<int>>;

    std::future_status poll(const Result& result)
    {
        return result.wait_for(std::chrono::seconds(0));
    }

    struct Table
    {
        Loads loads;
        std::mutex mutex;
        std::atomic<int32_t> open{0};

        // As ResourceManager does it: the map gets the load, the job gets the delivery.
        std::shared_ptr<Delivery> start(const std::string& key)
        {
            const auto load = std::make_shared<Load>();
            auto delivery = std::make_shared<Delivery>(loads, key, load, mutex, open);
            loads[key] = load;
            return delivery;
        }
    };
}

TEST_SUITE("PendingLoads")
{
    TEST_CASE("VK-1939: every caller of one load can poll a future of its own")
    {
        Table table;
        const auto delivery = table.start("wall");
        CHECK(table.open == 1);

        Result first = table.loads.at("wall")->addCaller();
        CHECK_FALSE(delivery->isShared());
        Result second = table.loads.at("wall")->addCaller();
        Result third = table.loads.at("wall")->addCaller();
        CHECK(delivery->isShared());
        for (const Result* result : {&first, &second, &third})
            CHECK(poll(*result) == std::future_status::timeout); // not "deferred"

        const auto data = std::make_shared<int>(7);
        delivery->deliver(data);
        for (Result* result : {&first, &second, &third})
        {
            REQUIRE(poll(*result) == std::future_status::ready);
            CHECK(result->get().get() == data.get());
        }
        CHECK(table.loads.empty());
        CHECK(table.open == 0);
    }

    TEST_CASE("VK-1942: a load that is dropped answers null and leaves the map")
    {
        Table table;
        auto delivery = table.start("wall");
        Result first = table.loads.at("wall")->addCaller();
        Result second = table.loads.at("wall")->addCaller();

        // The scheduler copies a request; only the last copy that goes drops the load.
        std::function<void()> job = [delivery] {};
        std::function<void()> copy = job;
        delivery.reset();
        job = nullptr;
        CHECK(poll(first) == std::future_status::timeout);
        copy = nullptr;

        REQUIRE(poll(first) == std::future_status::ready);
        REQUIRE(poll(second) == std::future_status::ready);
        CHECK(first.get().get() == nullptr);
        CHECK(second.get().get() == nullptr);
        CHECK(table.loads.empty()); // a later caller starts a new load
        CHECK(table.open == 0);
    }

    TEST_CASE("VK-1900: a load that was replaced neither removes nor claims the newer entry")
    {
        Table table;
        const auto before = table.start("wall");
        Result oldCaller = table.loads.at("wall")->addCaller();
        table.loads.erase("wall"); // the file was rewritten

        SUBCASE("nobody loaded it again")
        {
            CHECK_FALSE(before->close());
            before->deliver(std::make_shared<int>(1));
            CHECK(table.loads.empty());
        }
        SUBCASE("a newer load is in flight")
        {
            const auto after = table.start("wall");
            Result newCaller = table.loads.at("wall")->addCaller();

            CHECK_FALSE(before->close());
            before->deliver(std::make_shared<int>(1));
            CHECK(table.loads.contains("wall"));
            CHECK(poll(newCaller) == std::future_status::timeout);

            CHECK(after->close());
            after->deliver(std::make_shared<int>(2));
            CHECK(*newCaller.get() == 2);
        }
        CHECK(*oldCaller.get() == 1); // its own caller still gets what it asked for
        CHECK(table.open == 0);
    }

    TEST_CASE("VK-1942: a load answers once")
    {
        Table table;
        auto delivery = table.start("wall");
        Result result = table.loads.at("wall")->addCaller();
        delivery->deliver(std::make_shared<int>(3));
        delivery->deliver(std::make_shared<int>(4));
        delivery.reset();
        CHECK(*result.get() == 3);
        CHECK(table.open == 0);
    }
}
