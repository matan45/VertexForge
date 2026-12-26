#include <doctest.h>

#include <events/EventDispatcher.hpp>
#include <print/Log.hpp>

#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

// EventDispatcher::publish keeps one subscriber's exception from the publisher and from the other subscribers.
// It also kept it from the log, so a broken subscriber failed without a trace.

namespace
{
    using events::EventDispatcher;
    using events::ScopedSubscription;

    struct ErrorTestNotification : events::INotification
    {
        std::string_view getName() const override { return "DispatcherErrorTest"; }
    };

    struct OptionalTestCommand : events::ICommand<void>
    {
        std::string_view getName() const override { return "DispatcherOptionalTest"; }
    };

    ScopedSubscription listen(int& calls)
    {
        return ScopedSubscription(EventDispatcher::instance().subscribe<ErrorTestNotification>(
            [&calls](const ErrorTestNotification&) { ++calls; }));
    }

    ScopedSubscription failWith(const char* message)
    {
        return ScopedSubscription(EventDispatcher::instance().subscribe<ErrorTestNotification>(
            [message](const ErrorTestNotification&) { throw std::runtime_error(message); }));
    }

    // Counts the errors logged since construction that name the test notification and hold `needle`.
    class ErrorWatch
    {
    public:
        ErrorWatch()
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstNewSequence = util::logSequenceCounter.load();
        }

        int count(const std::string& needle) const
        {
            int found = 0;
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const util::LogEntry& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstNewSequence && entry.level == util::LogLevel::Error &&
                    entry.message.find("'DispatcherErrorTest'") != std::string::npos &&
                    entry.message.find(needle) != std::string::npos)
                {
                    ++found;
                }
            }
            return found;
        }

    private:
        uint64_t firstNewSequence = 0;
    };
}

TEST_SUITE("EventDispatcherErrors")
{
    TEST_CASE("a subscriber that throws is logged and the others are still called")
    {
        int before = 0;
        int after = 0;
        const ScopedSubscription first = listen(before);
        const ScopedSubscription broken = failWith("disk is full");
        const ScopedSubscription last = listen(after);

        const ErrorWatch log;
        CHECK_NOTHROW(EventDispatcher::instance().publish(ErrorTestNotification{}));

        CHECK(before == 1);
        CHECK(after == 1);
        CHECK(log.count("disk is full") == 1);
    }

    TEST_CASE("a subscriber that throws every frame does not flood the log")
    {
        const ScopedSubscription broken = failWith("every frame");
        const ErrorWatch log;
        for (int frame = 0; frame < 100; ++frame)
            EventDispatcher::instance().publish(ErrorTestNotification{});
        CHECK(log.count("every frame") == 7); // failures 1, 2, 4, 8, 16, 32 and 64

        // Each subscriber has its own count: another one that breaks is logged at once.
        const ScopedSubscription other = failWith("something else");
        EventDispatcher::instance().publish(ErrorTestNotification{});
        CHECK(log.count("something else") == 1);
        CHECK(log.count("every frame") == 7);
    }

    TEST_CASE("VK-1899: a missing command handler can be told from a handler that throws")
    {
        auto& dispatcher = EventDispatcher::instance();
        CHECK_FALSE(dispatcher.hasCommandHandler<OptionalTestCommand>());
        CHECK_THROWS(dispatcher.execute(OptionalTestCommand{}));

        dispatcher.registerCommandHandler<OptionalTestCommand>(
            [](const OptionalTestCommand&) { throw std::runtime_error("broken"); });
        CHECK(dispatcher.hasCommandHandler<OptionalTestCommand>());

        dispatcher.unregisterCommandHandler<OptionalTestCommand>();
        CHECK_FALSE(dispatcher.hasCommandHandler<OptionalTestCommand>());
    }
}
