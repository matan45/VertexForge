#include <doctest.h>

#include "dispatch/MainThreadQueue.hpp"

#include <atomic>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace
{
    // Pumps the queue the way EditorHandler's frame callback does until `done`.
    void pumpUntil(mcp::MainThreadQueue& queue, const std::future<void>& done)
    {
        while (done.wait_for(1ms) != std::future_status::ready)
        {
            queue.drain(8ms);
        }
    }
}

TEST_CASE("mcp queue: invoke runs on the draining thread and returns the value")
{
    mcp::MainThreadQueue queue;
    const auto mainId = std::this_thread::get_id();
    std::thread::id ranOn;
    nlohmann::json value;

    std::future<void> done = std::async(std::launch::async, [&]()
    {
        value = queue.invoke([&]()
        {
            ranOn = std::this_thread::get_id();
            return nlohmann::json{{"answer", 42}};
        }, 5000ms);
    });
    pumpUntil(queue, done);
    done.get();

    CHECK(ranOn == mainId);
    CHECK(value["answer"] == 42);
}

TEST_CASE("mcp queue: exceptions propagate to the caller")
{
    mcp::MainThreadQueue queue;
    std::future<void> done = std::async(std::launch::async, [&]()
    {
        CHECK_THROWS_AS(queue.invoke([]() -> nlohmann::json { throw std::runtime_error("bad"); }, 5000ms),
                        std::runtime_error);
    });
    pumpUntil(queue, done);
    done.get();
}

TEST_CASE("mcp queue: timeout cancels a task that has not started")
{
    mcp::MainThreadQueue queue;
    std::atomic<bool> ran{false};

    CHECK_THROWS_AS(queue.invoke([&]() { ran = true; return nlohmann::json(); }, 20ms), mcp::MainThreadTimeout);
    CHECK(queue.pending() == 1);

    // The cancelled item is skipped, not executed.
    CHECK(queue.drain(8ms) == 0);
    CHECK_FALSE(ran.load());
    CHECK(queue.pending() == 0);
}

TEST_CASE("mcp queue: a posted task keeps its turn after its caller has given up and gone")
{
    mcp::MainThreadQueue queue;
    std::vector<std::string> ran;
    std::thread::id ranOn;
    std::weak_ptr<std::string> owned;

    std::thread caller([&]()
    {
        CHECK_THROWS_AS(queue.invoke([&ran]() { ran.push_back("invoked"); return nlohmann::json(); }, 1ms),
                        mcp::MainThreadTimeout);

        auto text = std::make_shared<std::string>("first");
        owned = text;
        const std::future<nlohmann::json> waited = queue.post([&ran, &ranOn, text = std::move(text)]()
        {
            ran.push_back(*text);
            ranOn = std::this_thread::get_id();
            return nlohmann::json();
        });
        CHECK(waited.wait_for(1ms) == std::future_status::timeout);

        queue.post([&ran, text = std::string("second")]() { ran.push_back(text); return nlohmann::json(); });
    });
    caller.join();

    CHECK(queue.pending() == 3);
    CHECK_FALSE(owned.expired()); // only the queue holds the task now
    CHECK(ran.empty());

    CHECK(queue.drain(5000ms) == 2); // the invoked task was taken back
    CHECK((ran == std::vector<std::string>{"first", "second"}));
    CHECK(ranOn == std::this_thread::get_id());
    CHECK(owned.expired());
    CHECK(queue.drain(5000ms) == 0);
    CHECK(ran.size() == 2);
}

TEST_CASE("mcp queue: a posted task's future holds its value or its exception")
{
    mcp::MainThreadQueue queue;
    auto failed = queue.post([]() -> nlohmann::json { throw std::runtime_error("bad"); });
    auto answered = queue.post([]() { return nlohmann::json(42); });

    CHECK(queue.drain(5000ms) == 2);
    CHECK_THROWS_AS(failed.get(), std::runtime_error);
    CHECK(answered.get() == 42);
}

TEST_CASE("mcp queue: shutdown drops posted tasks and refuses later ones")
{
    mcp::MainThreadQueue queue;
    bool ran = false;
    const auto task = [&ran]() { ran = true; return nlohmann::json(); };

    auto pending = queue.post(task);
    queue.shutdown();
    REQUIRE(pending.wait_for(0ms) == std::future_status::ready); // whoever waits for it is let go at once
    CHECK_THROWS_AS(pending.get(), mcp::QueueShutdown);

    auto late = queue.post(task);
    REQUIRE(late.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(late.get(), mcp::QueueShutdown);
    CHECK(queue.pending() == 0);

    queue.reset();
    CHECK(queue.drain(8ms) == 0);
    CHECK_FALSE(ran);
}

TEST_CASE("mcp queue: shutdown fails pending and later work")
{
    mcp::MainThreadQueue queue;

    std::future<void> waiter = std::async(std::launch::async, [&]()
    {
        CHECK_THROWS_AS(queue.invoke([]() { return nlohmann::json(); }, 5000ms), mcp::QueueShutdown);
    });
    while (queue.pending() == 0)
    {
        std::this_thread::sleep_for(1ms);
    }
    queue.shutdown();
    waiter.get();

    CHECK_THROWS_AS(queue.invoke([]() { return nlohmann::json(); }, 10ms), mcp::QueueShutdown);

    queue.reset();
    std::future<void> again = std::async(std::launch::async, [&]()
    {
        CHECK(queue.invoke([]() { return nlohmann::json(1); }, 5000ms) == 1);
    });
    pumpUntil(queue, again);
    again.get();
}

TEST_CASE("mcp queue: drain respects the budget but always runs one task")
{
    mcp::MainThreadQueue queue;
    std::atomic<int> executed{0};
    std::vector<std::future<void>> callers;
    for (int i = 0; i < 3; ++i)
    {
        callers.push_back(std::async(std::launch::async, [&]()
        {
            queue.invoke([&]()
            {
                std::this_thread::sleep_for(5ms);
                ++executed;
                return nlohmann::json();
            }, 5000ms);
        }));
    }
    while (queue.pending() < 3)
    {
        std::this_thread::sleep_for(1ms);
    }

    CHECK(queue.drain(0ms) == 1);
    CHECK(executed.load() == 1);
    while (queue.pending() > 0)
    {
        queue.drain(100ms);
    }
    for (auto& caller : callers)
    {
        caller.get();
    }
    CHECK(executed.load() == 3);
}
