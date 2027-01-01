#pragma once

#include "HttpMessage.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mcp::http
{
    // Blocking-socket HTTP/1.1 server bound to the loopback interface only.
    // One accept thread + one thread per connection (capped). Written against
    // winsock directly: mType's WinSocketServer binds INADDR_ANY, which would
    // expose the editor to the network.
    //
    // A handler may return a streamed response (HttpResponse::stream); it then
    // owns the connection thread until it returns. stop() ends what waits on the
    // sockets, but a stream blocked waiting for data, or a handler blocked waiting
    // for the main thread, must be woken by its owner first (McpService closes the
    // EventStreamHub and the MainThreadQueue before stop()).
    //
    // start(), beginStop(), tryFinishStop() and stop() belong to one owner thread.
    class HttpServer
    {
    public:
        using Handler = std::function<HttpResponse(const HttpRequest&)>;

        struct Options
        {
            uint16_t port = 7878;  // 0 = ephemeral (tests)
            int maxConnections = 6;  // room for 2 SSE streams next to the POSTs
            std::chrono::milliseconds idleTimeout{60000};  // keep-alive idle before close
            std::chrono::milliseconds sendTimeout{30000};  // a client that does not read its reply loses its connection
            std::size_t maxBodyBytes = 4u * 1024u * 1024u;
        };

        HttpServer();
        ~HttpServer();

        HttpServer(const HttpServer&) = delete;
        HttpServer& operator=(const HttpServer&) = delete;

        // Binds 127.0.0.1:<port> and starts accepting. Returns false (with a
        // reason in `error`) when the port is taken or winsock fails.
        bool start(const Options& options, Handler handler, std::string& error);

        // Stops listening and returns at once (VK-1956). A connection that waits for a request ends; one whose request
        // is being handled sends its reply first. The owner then calls tryFinishStop() until it returns true, or stop().
        void beginStop();
        // After beginStop(): joins the connections that have ended. True when none is left. Never waits for a handler.
        bool tryFinishStop();
        // beginStop(), then waits for the handlers that still run; what they send is cut off.
        void stop();

        bool isRunning() const { return running.load(std::memory_order_acquire); }
        uint16_t boundPort() const { return port; }
        std::size_t activeConnections() const;

    private:
        struct Connection
        {
            uintptr_t socket = 0;
            std::thread thread;
            std::atomic<bool> busy{false};  // not waiting for a request: beginStop() leaves it alone
            std::atomic<bool> finished{false};
        };

        void acceptLoop();
        void serveConnection(Connection& connection);
        void reapFinished();
        void wakeIdleConnections();
        void releaseWinsock();

        Options opts;
        Handler handler;
        uintptr_t listenSocket = 0;
        uint16_t port = 0;
        bool winsockStarted = false;
        std::atomic<bool> running{false};
        std::thread acceptThread;

        mutable std::mutex connectionsMutex;
        std::vector<std::unique_ptr<Connection>> connections;
    };
}
