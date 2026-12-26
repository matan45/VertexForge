#include <doctest.h>

#include "../Window/window/PclPingWatcher.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

// VK-1840: MainLoop sent the PC latency ping marker (PCLMarker::ePCLatencyPing) every frame. The ping answers
// Streamline's PCL stats message, which sl.pcl posts (PostMessageW to our foreground window, or PostThreadMessageW to
// PCLOptions::idThread) only while an ETW consumer enables PCL. window::PclPingWatcher notices that message, through a
// thread-local WH_GETMESSAGE hook, when the main thread's queue hands it out with PM_REMOVE; MainLoop then sends the
// marker. These cases run on the test thread with a registered message of their own (never the real one), pump only
// with PeekMessageW (never GetMessage, so nothing blocks) and remove what they post before they end.

using window::PclPingWatcher;

namespace
{
    UINT testPingMessage()
    {
        const UINT message = RegisterWindowMessageW(L"VertexForge_VK1840_Test");
        REQUIRE(message != 0);
        return message;
    }

    // PostThreadMessageW fails until the thread has a message queue; the first USER call creates it.
    void ensureMessageQueue()
    {
        MSG msg{};
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    }

    void postToThisThread(UINT message)
    {
        REQUIRE(PostThreadMessageW(GetCurrentThreadId(), message, 0, 0) != FALSE);
    }

    // Removes (PM_REMOVE) and dispatches every queued `message` of this thread for `target` (nullptr: thread messages
    // and every window of the thread), as a message loop would. Returns how many it removed.
    int pump(UINT message, HWND target = nullptr)
    {
        int removed = 0;
        MSG msg{};
        while (PeekMessageW(&msg, target, message, message, PM_REMOVE) != FALSE)
        {
            DispatchMessageW(&msg);
            ++removed;
        }
        return removed;
    }

    // A message-only window of the test thread, destroyed (with its queued messages) when the case ends.
    struct MessageWindow
    {
        HWND handle = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);

        MessageWindow() = default;
        MessageWindow(const MessageWindow&) = delete;
        MessageWindow& operator=(const MessageWindow&) = delete;
        ~MessageWindow()
        {
            if (handle != nullptr)
                DestroyWindow(handle);
        }
    };
}

TEST_SUITE("PclPingWatcher")
{
    TEST_CASE("VK-1840 a thread message removed from the queue is a ping, taken once")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping); // nothing left over from another case

        PclPingWatcher watcher(ping);
        REQUIRE(watcher.isInstalled());
        CHECK_FALSE(watcher.takePing());

        postToThisThread(ping);
        CHECK_FALSE(watcher.takePing()); // posted, not handed out yet
        CHECK(pump(ping) == 1);
        CHECK(watcher.takePing());
        CHECK_FALSE(watcher.takePing()); // taking clears it

        // A flag, not a count: two pings removed between two takes are one.
        postToThisThread(ping);
        postToThisThread(ping);
        CHECK(pump(ping) == 2);
        CHECK(watcher.takePing());
        CHECK_FALSE(watcher.takePing());
    }

    TEST_CASE("VK-1840 a message posted to a window of the thread is a ping once it is removed and dispatched")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping);

        const MessageWindow target;
        REQUIRE(target.handle != nullptr);

        PclPingWatcher watcher(ping);
        REQUIRE(watcher.isInstalled());

        REQUIRE(PostMessageW(target.handle, ping, 0, 0) != FALSE);
        CHECK_FALSE(watcher.takePing());
        CHECK(pump(ping, target.handle) == 1);
        CHECK(watcher.takePing());
        CHECK_FALSE(watcher.takePing());
    }

    TEST_CASE("VK-1840 a peek that leaves the message in the queue is no ping")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping);

        PclPingWatcher watcher(ping);
        REQUIRE(watcher.isInstalled());

        // GLFW peeks with PM_NOREMOVE while it handles a key; only the removal counts, so each ping counts once.
        postToThisThread(ping);
        MSG msg{};
        REQUIRE(PeekMessageW(&msg, nullptr, ping, ping, PM_NOREMOVE) != FALSE);
        CHECK(msg.message == ping);
        CHECK_FALSE(watcher.takePing());

        CHECK(pump(ping) == 1);
        CHECK(watcher.takePing());
    }

    TEST_CASE("VK-1840 other messages are no ping")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        const UINT other = RegisterWindowMessageW(L"VertexForge_VK1840_Test_Other");
        REQUIRE(other != 0);
        REQUIRE(other != ping);
        pump(ping);
        pump(other);
        pump(WM_USER + 1);

        PclPingWatcher watcher(ping);
        REQUIRE(watcher.isInstalled());

        postToThisThread(other);
        postToThisThread(WM_USER + 1);
        CHECK(pump(other) == 1);
        CHECK(pump(WM_USER + 1) == 1);
        CHECK_FALSE(watcher.takePing());
    }

    TEST_CASE("VK-1840 one watcher per thread: a second one installs nothing while the first lives")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping);

        PclPingWatcher first(ping);
        REQUIRE(first.isInstalled());
        {
            PclPingWatcher second(ping);
            CHECK_FALSE(second.isInstalled());

            postToThisThread(ping);
            CHECK(pump(ping) == 1);
            CHECK(first.takePing());
            CHECK_FALSE(second.takePing());
        }

        // Destroying the second one left the first one's hook in place.
        CHECK(first.isInstalled());
        postToThisThread(ping);
        CHECK(pump(ping) == 1);
        CHECK(first.takePing());
    }

    TEST_CASE("VK-1840 message id 0 installs nothing")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping);

        PclPingWatcher none(0);
        CHECK_FALSE(none.isInstalled());
        CHECK_FALSE(none.takePing());

        // It does not take the thread's place: a real watcher still installs beside it.
        PclPingWatcher watcher(ping);
        CHECK(watcher.isInstalled());
        postToThisThread(ping);
        CHECK(pump(ping) == 1);
        CHECK(watcher.takePing());
        CHECK_FALSE(none.takePing());
    }

    TEST_CASE("VK-1840 a new watcher installs once the previous one is destroyed, and sees only later pings")
    {
        ensureMessageQueue();
        const UINT ping = testPingMessage();
        pump(ping);

        {
            PclPingWatcher first(ping);
            REQUIRE(first.isInstalled());
            postToThisThread(ping);
            CHECK(pump(ping) == 1);
            CHECK(first.takePing());
        }

        // Removed while no watcher exists: nobody keeps it.
        postToThisThread(ping);
        CHECK(pump(ping) == 1);

        PclPingWatcher next(ping);
        CHECK(next.isInstalled());
        CHECK_FALSE(next.takePing());
        postToThisThread(ping);
        CHECK(pump(ping) == 1);
        CHECK(next.takePing());
    }
}
