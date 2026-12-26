#include <doctest.h>
#include <resource/ResourceLoadScheduler.hpp>
#include <resource/ResourceLoadTypes.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <resource/AssetTypes.hpp>
#include <resource/CancellationToken.hpp>
#include <asset/AssetGUID.hpp>
#include <cpumem/CpuMemoryManager.hpp>
#include <threading/JobSystem.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

// ============================================================
// VK-1817: a finished load starts the next one by itself.
//
// The callers that block on a queued load (std::future::get on the main
// thread) pump nothing while they wait, so once every slot was busy they
// waited forever: only submit(), update() and pump() started loads.
//
// Unlike the other scheduler suites these cases run the real JobSystem.
// Nothing here waits without a deadline, so a load that never starts
// fails its case. The loads own what they touch (shared pointers): one
// that ran late would otherwise write into a dead stack frame.
// ============================================================

namespace
{
    using resource::LoadStage;
    using resource::ResourceLoadScheduler;
    using resource::ResourceSchedulerConfig;

    // Only a failing case ever waits this long
    constexpr auto kDeadline = std::chrono::seconds(10);

    class Latch
    {
    public:
        void open()
        {
            {
                std::scoped_lock lock(mutex);
                opened = true;
            }
            changed.notify_all();
        }

        bool isOpen() const
        {
            std::scoped_lock lock(mutex);
            return opened;
        }

        // False when nobody opened it before the deadline
        bool wait() const
        {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, kDeadline, [this] { return opened; });
        }

    private:
        mutable std::mutex mutex;
        mutable std::condition_variable changed;
        bool opened = false;
    };

    using LatchPtr = std::shared_ptr<Latch>;

    // Pumps until nothing is queued or running; returns how many loads completed. A load that ends between a pump and
    // the look at the stats is counted by the next pump, so it takes two quiet ones.
    uint32_t settle()
    {
        auto& scheduler = ResourceLoadScheduler::instance();
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        uint32_t completed = 0;
        for (int quiet = 0; quiet < 2 && std::chrono::steady_clock::now() < deadline;)
        {
            scheduler.pump();
            const resource::SchedulerStats stats = scheduler.getStats();
            completed += stats.completedThisFrame;
            const bool idle = stats.pendingCount == 0 && stats.inFlightCount == 0 && stats.completedThisFrame == 0;
            quiet = idle ? quiet + 1 : 0;
            std::this_thread::yield();
        }
        return completed;
    }

    // The JobSystem and the scheduler with a number of slots, and everything put back at the end of the case.
    class SchedulerScope
    {
    public:
        explicit SchedulerScope(uint32_t slots)
        {
            threading::JobSystem::instance().init();
            scheduler.init({});
            settle(); // whatever the other cases left behind

            ResourceSchedulerConfig config;
            config.maxConcurrentLoads = slots;
            scheduler.init(config);
        }

        ~SchedulerScope()
        {
            for (const LatchPtr& latch : latches)
            {
                latch->open(); // a case that failed early may have left loads waiting
            }
            cpuMemory.setBudget(budgetBefore);
            scheduler.init({});
            settle();
            threading::JobSystem::instance().shutdown();
        }

        SchedulerScope(const SchedulerScope&) = delete;
        SchedulerScope& operator=(const SchedulerScope&) = delete;

        LatchPtr latch()
        {
            latches.push_back(std::make_shared<Latch>());
            return latches.back();
        }

        uint64_t submit(std::function<void()> work, uint64_t estimatedBytes = 0,
                        resource::CancellationToken::Ptr cancellation = nullptr)
        {
            resource::LoadRequest request;
            request.guid = asset::AssetGUID::generate();
            request.assetType = resource::AssetType::Texture;
            request.estimatedBytes = estimatedBytes;
            request.cancellation = std::move(cancellation);
            request.executeLoad = std::move(work);
            return scheduler.submit(std::move(request));
        }

        ResourceLoadScheduler& scheduler = ResourceLoadScheduler::instance();
        memory::CpuMemoryManager& cpuMemory = memory::CpuMemoryManager::instance();

    private:
        uint64_t budgetBefore = cpuMemory.budget();
        std::vector<LatchPtr> latches;
    };

    LoadStage finalStageOf(uint64_t requestId)
    {
        const auto records = ResourceLoadScheduler::instance().getRecentCompletions();
        const auto it = std::find_if(records.begin(), records.end(),
            [requestId](const auto& record) { return record.requestId == requestId; });
        REQUIRE(it != records.end());
        return it->finalStage;
    }
}

TEST_SUITE("LoadFinishedDispatch")
{

TEST_CASE("VK-1817: a finished load starts the one that waited for its slot")
{
    SchedulerScope scope(1);
    const LatchPtr release = scope.latch();
    const LatchPtr secondRan = scope.latch();

    scope.submit([release] { release->wait(); });
    scope.submit([secondRan] { secondRan->open(); });
    REQUIRE(scope.scheduler.getStats().inFlightCount == 1);
    REQUIRE(scope.scheduler.getStats().pendingCount == 1);

    // From here this thread only waits, as in a blocking get(): no submit, no update, no pump
    release->open();
    CHECK(secondRan->wait());
}

TEST_CASE("VK-1817: a finished load starts the one the memory gate held back")
{
    SchedulerScope scope(4); // slots stay free, so only the gate can hold a load back
    REQUIRE(scope.cpuMemory.outstandingReservations() == 0);
    scope.cpuMemory.setBudget(resource::AssetLifecycleManager::instance().getTotalTrackedBytes() + 1000);

    uint64_t secondBytes = 0;
    SUBCASE("fits once the first one is done") { secondBytes = 800; }
    SUBCASE("larger than the whole budget") { secondBytes = 5000; } // alone, the escape valve lets it in

    const LatchPtr release = scope.latch();
    const LatchPtr secondRan = scope.latch();
    scope.submit([release] { release->wait(); }, 800);
    scope.submit([secondRan] { secondRan->open(); }, secondBytes);
    REQUIRE(scope.scheduler.getStats().inFlightCount == 1);
    REQUIRE(scope.scheduler.getStats().pendingCount == 1);
    CHECK(scope.cpuMemory.outstandingReservations() == 800);

    release->open();
    CHECK(secondRan->wait());

    settle();
    CHECK(scope.cpuMemory.outstandingReservations() == 0);
}

TEST_CASE("VK-1817: a load that throws starts the next one and is reported as failed")
{
    SchedulerScope scope(1);
    const LatchPtr release = scope.latch();
    const LatchPtr secondRan = scope.latch();

    uint64_t first = 0;
    SUBCASE("a std::exception")
    {
        first = scope.submit([release] { release->wait(); throw std::runtime_error("broken file"); }, 64);
    }
    SUBCASE("anything else")
    {
        first = scope.submit([release] { release->wait(); throw 42; }, 64);
    }
    const uint64_t second = scope.submit([secondRan] { secondRan->open(); });
    REQUIRE(scope.scheduler.getStats().pendingCount == 1);

    release->open();
    CHECK(secondRan->wait());

    settle();
    CHECK(finalStageOf(first) == LoadStage::Failed);
    CHECK(finalStageOf(second) == LoadStage::Completed);
    CHECK(scope.cpuMemory.outstandingReservations() == 0);
}

TEST_CASE("VK-1817: a load that a finishing one ran on its own thread starts the next one too")
{
    // A worker with a full queue runs what it hands over itself. That load has ended, but it holds the slot until the
    // next poll, and this thread polls nothing.
    SchedulerScope scope(1);
    auto& jobSystem = threading::JobSystem::instance();

    struct Shared
    {
        std::atomic<uint32_t> holding{0};
        std::atomic<bool> queueFull{false};
        std::thread::id firstThread;
        std::thread::id secondThread;
    };
    const auto shared = std::make_shared<Shared>();
    const LatchPtr release = scope.latch();
    const LatchPtr hold = scope.latch();
    const LatchPtr thirdRan = scope.latch();
    const uint32_t otherWorkers = jobSystem.getWorkerThreadCount() - 2; // without this thread and the first load's

    scope.submit([shared, release, hold, otherWorkers, &jobSystem]
    {
        shared->firstThread = std::this_thread::get_id();
        release->wait();

        // Every other worker waits in a job, so nobody takes anything out of this worker's queue. It is full when a
        // job runs right here.
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        while (!shared->queueFull && std::chrono::steady_clock::now() < deadline)
        {
            const bool othersHeld = shared->holding == otherWorkers;
            jobSystem.enqueue([shared, hold, othersHeld]
            {
                if (std::this_thread::get_id() != shared->firstThread)
                {
                    ++shared->holding;
                    hold->wait();
                }
                else if (othersHeld)
                {
                    shared->queueFull = true;
                }
            }, threading::JobPriority::LOW);
        }
    });
    scope.submit([shared] { shared->secondThread = std::this_thread::get_id(); });
    scope.submit([thirdRan] { thirdRan->open(); });
    REQUIRE(scope.scheduler.getStats().pendingCount == 2);

    release->open();
    CHECK(thirdRan->wait());
    hold->open();

    CHECK(shared->queueFull);
    CHECK(shared->secondThread == shared->firstThread); // else the case did not test what it says
}

TEST_CASE("VK-1817: finishing loads, pump and update together run every load once")
{
    // This thread keeps the scheduler busy all the time. The finished loads must not all queue up behind it: with every
    // worker waiting there, no load runs.
    constexpr uint32_t kLoads = 200;
    SchedulerScope scope(3);

    struct Shared
    {
        std::array<std::atomic<uint32_t>, kLoads> runs{};
        std::atomic<uint32_t> finished{0};
    };
    const auto shared = std::make_shared<Shared>();
    const LatchPtr allRan = scope.latch();
    for (uint32_t i = 0; i < kLoads; ++i)
    {
        scope.submit([shared, allRan, i]
        {
            ++shared->runs[i];
            if (++shared->finished == kLoads)
            {
                allRan->open();
            }
        });
    }

    uint32_t completed = 0;
    const auto deadline = std::chrono::steady_clock::now() + kDeadline;
    while (!allRan->isOpen() && std::chrono::steady_clock::now() < deadline)
    {
        scope.scheduler.update({0.0f, 0.0f, 0.0f});
        scope.scheduler.pump();
        completed += scope.scheduler.getStats().completedThisFrame;
    }
    CHECK(allRan->isOpen());

    completed += settle();
    CHECK(completed == kLoads); // each one counted in exactly one frame
    for (uint32_t i = 0; i < kLoads; ++i)
    {
        CAPTURE(i);
        CHECK(shared->runs[i].load() == 1);
    }
}

TEST_CASE("VK-1817: a load that runs inside submit does not dispatch again")
{
    // Without a running JobSystem the load runs on the submitting thread, which holds the scheduler's mutex:
    // dispatching from its end would lock that mutex a second time.
    ResourceLoadScheduler& scheduler = ResourceLoadScheduler::instance();
    threading::JobSystem::instance().init();
    scheduler.init({});
    settle();
    threading::JobSystem::instance().shutdown();

    ResourceSchedulerConfig config;
    config.maxConcurrentLoads = 0;
    scheduler.init(config);

    struct Shared
    {
        std::atomic<int> runs{0};
        std::array<int, 4> runsAfter{};
        Latch finished;
    };
    const auto shared = std::make_shared<Shared>();
    std::thread([shared]
    {
        ResourceLoadScheduler& inner = ResourceLoadScheduler::instance();
        for (int i = 0; i < 3; ++i)
        {
            resource::LoadRequest request;
            request.guid = asset::AssetGUID::generate();
            request.executeLoad = [shared] { ++shared->runs; };
            inner.submit(std::move(request));
        }
        shared->runsAfter[0] = shared->runs;

        ResourceSchedulerConfig oneSlot;
        oneSlot.maxConcurrentLoads = 1;
        inner.init(oneSlot);
        for (size_t i = 1; i < shared->runsAfter.size(); ++i)
        {
            inner.pump();
            shared->runsAfter[i] = shared->runs;
        }
        shared->finished.open();
    }).detach(); // a deadlocked thread could never be joined

    if (!shared->finished.wait())
    {
        MESSAGE("a load that ran inline deadlocked on the scheduler's mutex");
        std::abort(); // the mutex stays locked, so every later scheduler case would hang; doctest reports this one
    }

    CHECK(shared->runsAfter[0] == 0);
    CHECK(shared->runsAfter[1] == 1); // it keeps its slot until the next poll
    CHECK(shared->runsAfter[2] == 2);
    CHECK(shared->runsAfter[3] == 3);

    scheduler.init({});
    settle();
}

TEST_CASE("VK-1817: shutdown with loads running and queued")
{
    SchedulerScope scope(1);

    struct Shared
    {
        std::atomic<bool> firstEnded{false};
        std::atomic<int> queuedRuns{0};
    };
    const auto shared = std::make_shared<Shared>();
    const auto cancellation = resource::CancellationToken::create();
    const LatchPtr started = scope.latch();

    scope.submit([shared, cancellation, started]
    {
        started->open();
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        while (!cancellation->isCancelled() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        // Needs the scheduler's mutex. shutdown() held it while it waited, so this load ended only after shutdown()
        // had given up on it, 5 seconds later.
        ResourceLoadScheduler::instance().getStats();
        shared->firstEnded = true;
    }, 0, cancellation);
    scope.submit([shared] { ++shared->queuedRuns; });
    REQUIRE(started->wait());
    REQUIRE(scope.scheduler.getStats().pendingCount == 1);

    scope.scheduler.shutdown();
    CHECK(shared->firstEnded);
    CHECK(shared->queuedRuns == 1); // shutdown() ran it; the load that ended did not start it again
    CHECK(scope.scheduler.getStats().pendingCount == 0);
    CHECK(scope.scheduler.getStats().inFlightCount == 0);

    // The next init() lets finished loads start others again
    ResourceSchedulerConfig config;
    config.maxConcurrentLoads = 1;
    scope.scheduler.init(config);
    const LatchPtr release = scope.latch();
    const LatchPtr secondRan = scope.latch();
    scope.submit([release] { release->wait(); });
    scope.submit([secondRan] { secondRan->open(); });
    release->open();
    CHECK(secondRan->wait());
}

}
