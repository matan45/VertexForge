#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include <doctest.h>

#include "McpService.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "tools/CoreTools.hpp"
#include "tools/ImportAnnouncer.hpp"
#include "transport/HttpServer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// How the MCP server stops, over real loopback sockets. VK-1987: on Windows shutdown() does not wake a waiting recv() or
// send(), so stop() waited for the client or the idle timeout. VK-1956: a restart from the preferences waited for the
// tool call that still ran, and dropped what it announced.

using namespace std::chrono_literals;

namespace
{
    using mcp::http::HttpRequest;
    using mcp::http::HttpResponse;
    using mcp::http::HttpServer;

    // Far below the 60 s after which the server gives an idle client up, far above a slow machine.
    constexpr auto promptly = 15s;

    struct WinsockScope
    {
        WinsockScope()
        {
            WSADATA data{};
            WSAStartup(MAKEWORD(2, 2), &data);
        }
        ~WinsockScope() { WSACleanup(); }
    };

    class Client
    {
    public:
        explicit Client(uint16_t port) : handle(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP))
        {
            REQUIRE(handle != INVALID_SOCKET);
            DWORD timeout = 20000;
            ::setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            // Windows asks a closed port again for 2 s otherwise.
            TCP_INITIAL_RTO_PARAMETERS once{TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
            DWORD ignored = 0;
            ::WSAIoctl(handle, SIO_TCP_INITIAL_RTO, &once, sizeof(once), nullptr, 0, &ignored, nullptr, nullptr);

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            connected = ::connect(handle, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
        }
        ~Client() { ::closesocket(handle); }
        Client(const Client&) = delete;
        Client& operator=(const Client&) = delete;

        bool isConnected() const { return connected; }

        bool trySend(std::string_view bytes) const
        {
            return ::send(handle, bytes.data(), static_cast<int>(bytes.size()), 0) == static_cast<int>(bytes.size());
        }

        void send(std::string_view bytes) const { REQUIRE(trySend(bytes)); }

        // Up to `end`, or what came before the connection closed.
        std::string readUntil(std::string_view end) const
        {
            std::string received;
            char buffer[4096];
            while (received.find(end) == std::string::npos)
            {
                const int n = ::recv(handle, buffer, sizeof(buffer), 0);
                if (n <= 0)
                    break;
                received.append(buffer, static_cast<std::size_t>(n));
            }
            return received;
        }

        std::string readUntilClosed() const
        {
            std::string received;
            char buffer[4096];
            for (int n = 0; (n = ::recv(handle, buffer, sizeof(buffer), 0)) > 0;)
                received.append(buffer, static_cast<std::size_t>(n));
            return received;
        }

        // With pauses, so that most of a large reply is still on its way when the server is done with it.
        std::string readSlowlyUntilClosed() const
        {
            std::string received;
            std::vector<char> buffer(64 * 1024);
            for (int n = 0; (n = ::recv(handle, buffer.data(), static_cast<int>(buffer.size()), 0)) > 0;)
            {
                received.append(buffer.data(), static_cast<std::size_t>(n));
                std::this_thread::sleep_for(1ms);
            }
            return received;
        }

    private:
        SOCKET handle;
        bool connected = false;
    };

    std::string request(const std::string& path, const std::string& body = "{}", uint16_t port = 80,
                        const std::string& headers = {})
    {
        return "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n" + headers +
            "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // The last one of a client.
    std::string closingRequest(const std::string& path)
    {
        return request(path, "{}", 80, "Connection: close\r\n");
    }

    std::string toolCall(uint16_t port, const std::string& tool)
    {
        return request("/mcp", R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")" + tool +
                                   R"(","arguments":{}}})", port);
    }

    template <typename Action>
    std::chrono::milliseconds elapsed(Action&& action)
    {
        const auto start = std::chrono::steady_clock::now();
        action();
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    }

    template <typename Condition>
    bool waitFor(Condition&& condition)
    {
        const auto giveUp = std::chrono::steady_clock::now() + promptly;
        while (!condition())
        {
            if (std::chrono::steady_clock::now() > giveUp)
                return false;
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    // Holds a handler until the test opens it, or for so long that a server which waits for it fails the test. Declared
    // after the server, so that a failed REQUIRE opens it before the server waits for that handler.
    class Gate
    {
    public:
        struct State
        {
            std::atomic<bool> reached{false};
            std::atomic<bool> open{false};

            void pass()
            {
                reached = true;
                const auto giveUp = std::chrono::steady_clock::now() + 2 * promptly;
                while (!open && std::chrono::steady_clock::now() < giveUp)
                    std::this_thread::sleep_for(1ms);
            }
        };

        ~Gate() { open(); }
        void open() const { state->open = true; }
        bool reached() const { return state->reached; }

        const std::shared_ptr<State> state = std::make_shared<State>();
    };

    HttpResponse answer(const HttpRequest&)
    {
        return HttpResponse::json(200, R"({"ok":true})");
    }

    // More than the sockets buffer.
    HttpResponse largeAnswer(const HttpRequest&)
    {
        return HttpResponse::text(200, std::string(64u << 20, 'x'));
    }

    mcp::ToolDef workerTool(const std::string& name, mcp::ToolHandler handler)
    {
        mcp::ToolDef tool;
        tool.name = name;
        tool.affinity = mcp::ThreadAffinity::Worker;
        tool.handler = std::move(handler);
        return tool;
    }

    bool pumpUntilRetiredAreGone(mcp::McpService& service)
    {
        return waitFor([&]
        {
            service.drain();
            return !service.hasRetired();
        });
    }
}

TEST_SUITE("McpServerStop")
{
    TEST_CASE("VK-1987: stop() does not wait for a client that keeps its connection")
    {
        const WinsockScope winsock;
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0}, answer, error));
        const uint16_t port = server.boundPort();

        const Client client(port);
        REQUIRE(client.isConnected());
        SUBCASE("idle after a request")
        {
            client.send(request("/a"));
            CHECK(client.readUntil(R"({"ok":true})").find("Connection: close") == std::string::npos);
        }
        SUBCASE("silent") {}
        SUBCASE("half a request sent") { client.send("POST /a HT"); }
        REQUIRE(waitFor([&] { return server.activeConnections() == 1; }));

        CHECK(elapsed([&] { server.stop(); }) < promptly);
        CHECK(server.activeConnections() == 0);
        CHECK(client.readUntilClosed().empty());

        // The client still holds its end; the port is free all the same.
        REQUIRE(server.start({.port = port}, answer, error));
        const Client next(port);
        next.send(request("/a"));
        CHECK(next.readUntil(R"({"ok":true})").find("200") != std::string::npos);
    }

    TEST_CASE("VK-1987: stop() does not wait for a client that does not read its reply")
    {
        const WinsockScope winsock;
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0}, largeAnswer, error));
        const Client client(server.boundPort());
        client.send(request("/a"));
        REQUIRE(waitFor([&] { return server.activeConnections() == 1; }));
        std::this_thread::sleep_for(200ms); // until its send() waits
        CHECK(elapsed([&] { server.stop(); }) < promptly);
    }

    TEST_CASE("VK-1987: a client that does not read its reply loses its connection")
    {
        const WinsockScope winsock;
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0, .sendTimeout = 300ms}, largeAnswer, error));
        const Client client(server.boundPort());
        client.send(request("/a"));
        REQUIRE(waitFor([&] { return server.activeConnections() == 1; }));
        CHECK(waitFor([&] { return server.activeConnections() == 0; }));
        CHECK(server.isRunning());
    }

    TEST_CASE("VK-1956: beginStop() lets a running request finish")
    {
        const WinsockScope winsock;
        std::atomic<int> handled{0};
        HttpServer server;
        HttpServer next;
        const Gate gate;
        std::string error;
        REQUIRE(server.start({.port = 0}, [&handled, state = gate.state](const HttpRequest& r)
        {
            ++handled;
            if (r.path() == "/slow")
                state->pass();
            return HttpResponse::json(200, R"({"done":true})");
        }, error));
        const uint16_t port = server.boundPort();

        const Client idle(port);
        idle.send(request("/a"));
        CHECK_FALSE(idle.readUntil(R"({"done":true})").empty());
        const Client slow(port);
        slow.send(request("/slow"));
        REQUIRE(waitFor([&] { return gate.reached(); }));

        CHECK(elapsed([&] { server.beginStop(); }) < promptly);
        CHECK_FALSE(server.isRunning());
        CHECK_FALSE(server.tryFinishStop());
        CHECK(idle.readUntilClosed().empty());
        CHECK_FALSE(Client(port).isConnected());
        slow.send(request("/again")); // behind the running one: must not be handled
        CHECK_FALSE(server.start({.port = 0}, answer, error));

        // Its port is free already.
        REQUIRE_MESSAGE(next.start({.port = port}, answer, error), error);
        const Client fresh(port);
        fresh.send(request("/a"));
        CHECK(fresh.readUntil(R"({"ok":true})").find("200") != std::string::npos);
        CHECK_FALSE(server.tryFinishStop());

        gate.open();
        const std::string reply = slow.readUntil(R"({"done":true})");
        CHECK(reply.find(R"({"done":true})") != std::string::npos);
        CHECK(reply.find("Connection: close") != std::string::npos);
        CHECK(waitFor([&] { return server.tryFinishStop(); }));
        CHECK(handled == 2);
        CHECK(next.isRunning());
    }

    // Closing a socket that has unread bytes resets the connection, and what the client has not read yet is lost.
    TEST_CASE("VK-1987: a stop does not cut a reply short")
    {
        const WinsockScope winsock;
        constexpr std::size_t bodySize = 4u << 20;
        std::atomic<int> handled{0};
        HttpServer server;
        const Gate gate;
        std::string error;
        REQUIRE(server.start({.port = 0}, [&handled, state = gate.state](const HttpRequest&)
        {
            ++handled;
            state->pass();
            return HttpResponse::text(200, std::string(bodySize, '#'));
        }, error));
        const Client client(server.boundPort());

        bool stopWhileSent = false;
        bool clientCloses = false; // otherwise its next request is there already
        SUBCASE("while the request is handled, the next one is there") {}
        SUBCASE("while the reply is sent, the next request is there") { stopWhileSent = true; }
        SUBCASE("while the request is handled, the client asked for the close") { clientCloses = true; }
        SUBCASE("while the reply is sent, the client asked for the close") { stopWhileSent = clientCloses = true; }

        client.send(clientCloses ? closingRequest("/large") : request("/large"));
        REQUIRE(waitFor([&] { return gate.reached(); }));
        if (!clientCloses)
            client.send(request("/next"));
        if (stopWhileSent)
        {
            gate.open();
            std::this_thread::sleep_for(200ms); // until its send() waits
        }
        server.beginStop();
        gate.open();

        auto reading = std::async(std::launch::async, [&client] { return client.readSlowlyUntilClosed(); });
        CHECK(waitFor([&] { return server.tryFinishStop(); }));
        const std::string reply = reading.get();
        CHECK(static_cast<std::size_t>(std::ranges::count(reply, '#')) == bodySize);
        CHECK(handled == 1);
    }

    TEST_CASE("VK-1987: a request that comes after the stop does not cost the client the reply before it")
    {
        const WinsockScope winsock;
        const std::string body(32 * 1024, '#'); // the sockets buffer it, so the server is done before the client reads
        std::atomic<int> handled{0};
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0}, [&](const HttpRequest&)
        {
            ++handled;
            return HttpResponse::text(200, body);
        }, error));
        const Client client(server.boundPort());
        client.send(request("/a"));
        REQUIRE(waitFor([&] { return handled == 1; }));
        std::this_thread::sleep_for(200ms); // until it waits for the next request

        server.beginStop();
        client.send(request("/next"));
        std::this_thread::sleep_for(20ms); // until a reset would have come back
        const std::string reply = client.readUntilClosed();
        CHECK(static_cast<std::size_t>(std::ranges::count(reply, '#')) == body.size());
        CHECK(handled == 1);
        CHECK(waitFor([&] { return server.tryFinishStop(); }));
    }

    TEST_CASE("VK-1987: a client that asked for the close and keeps its socket takes no place from the others")
    {
        const WinsockScope winsock;
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0}, answer, error));
        std::vector<std::unique_ptr<Client>> clients;
        int served = 0;
        for (int i = 0; i < 40; ++i)
        {
            clients.push_back(std::make_unique<Client>(server.boundPort()));
            REQUIRE(clients.back()->isConnected());
            clients.back()->send(closingRequest("/a"));
            if (clients.back()->readUntilClosed().find(R"({"ok":true})") != std::string::npos)
                ++served;
        }
        CHECK(served == 40);
    }

    TEST_CASE("VK-1987: a stopping server gives up a client that goes on sending")
    {
        const WinsockScope winsock;
        HttpServer server;
        std::string error;
        REQUIRE(server.start({.port = 0}, answer, error));
        const Client client(server.boundPort());
        client.send(request("/a"));
        REQUIRE_FALSE(client.readUntil(R"({"ok":true})").empty());

        std::atomic<bool> stopped{false};
        auto sending = std::async(std::launch::async, [&]
        {
            while (!stopped && client.trySend("x"))
                std::this_thread::sleep_for(1ms);
        });
        server.beginStop();
        CHECK(waitFor([&] { return server.tryFinishStop(); }));
        stopped = true;
        sending.get();
    }

    TEST_CASE("VK-1956: a restart does not wait for a running call, and its import is announced")
    {
        const WinsockScope winsock;
        std::vector<std::thread::id> announcedOn;
        std::vector<std::string> announced;
        const events::ScopedSubscription subscription{
            events::EventDispatcher::instance().subscribe<events::resource::ImportCompletedNotification>(
                [&](const events::resource::ImportCompletedNotification& notification)
                {
                    announcedOn.push_back(std::this_thread::get_id());
                    for (const services::ImportResult& result : notification.results)
                        announced.push_back(result.outputPath);
                })};

        mcp::McpService service;
        const Gate gate;
        service.registry().add(workerTool("slow_import", [&service, state = gate.state](const nlohmann::json&)
        {
            state->pass();
            controllers::ImportFileResult written;
            written.success = true;
            written.outputPath = "C:/game/crate.vfMesh";
            controllers::ImportResult result;
            result.fileResults = {written};
            const mcp::tools::ToolContext context{service.mainThreadQueue()};
            return mcp::ToolResult::ok({{"notified", mcp::tools::announceImportCompleted(context, result).notified}});
        }));

        REQUIRE(service.start(0, ""));
        const uint16_t oldPort = service.status().port;
        const Client agent(oldPort);
        agent.send(toolCall(oldPort, "slow_import"));
        REQUIRE(waitFor([&] { return gate.reached(); }));

        bool restarted = false;
        CHECK(elapsed([&] { restarted = service.start(0, ""); }) < promptly);
        REQUIRE(restarted);
        const mcp::McpStatus status = service.status();
        CHECK(status.state == mcp::McpStatus::State::Listening);
        CHECK(status.connections == 0);
        CHECK(status.finishingCalls == 1);

        const Client next(status.port);
        next.send(request("/mcp", R"({"jsonrpc":"2.0","id":7,"method":"ping"})", status.port));
        CHECK(next.readUntil(R"("result":{}})").find("200") != std::string::npos);
        service.drain();
        CHECK(service.hasRetired());

        gate.open();
        CHECK(pumpUntilRetiredAreGone(service));
        CHECK(service.status().finishingCalls == 0);
        CHECK(service.isRunning());
        REQUIRE(announced.size() == 1);
        CHECK(announced[0] == "C:/game/crate.vfMesh");
        CHECK(announcedOn[0] == std::this_thread::get_id());
        const std::string reply = agent.readUntilClosed();
        CHECK(reply.find(R"("notified":true)") != std::string::npos);
        CHECK(reply.find("Connection: close") != std::string::npos);
    }

    TEST_CASE("VK-1956: a call that outlives the switched-off server still reaches the main thread")
    {
        const WinsockScope winsock;
        mcp::McpService service;
        const Gate gate;
        service.registry().add(workerTool("late", [&service, state = gate.state](const nlohmann::json&)
        {
            state->pass();
            const mcp::tools::ToolContext context{service.mainThreadQueue()};
            return mcp::ToolResult::ok(context.runOnMain([] { return nlohmann::json{{"answer", 42}}; }));
        }));

        REQUIRE(service.start(0, ""));
        const uint16_t port = service.status().port;
        const Client agent(port);
        agent.send(toolCall(port, "late"));
        REQUIRE(waitFor([&] { return gate.reached(); }));

        CHECK(elapsed([&] { service.retire(); }) < promptly);
        CHECK_FALSE(service.isRunning());
        CHECK(service.status().state == mcp::McpStatus::State::Off);
        CHECK_FALSE(Client(port).isConnected());

        gate.open();
        CHECK(pumpUntilRetiredAreGone(service));
        CHECK(agent.readUntilClosed().find(R"("answer":42)") != std::string::npos);
    }

    TEST_CASE("VK-1956: stop() fails what still waits for the main thread")
    {
        const WinsockScope winsock;
        std::atomic<bool> ran{false};
        mcp::McpService service;
        mcp::ToolDef tool;
        tool.name = "on_main";
        tool.timeout = 60s;
        tool.handler = [&ran](const nlohmann::json&)
        {
            ran = true;
            return mcp::ToolResult::ok({});
        };
        service.registry().add(std::move(tool));

        REQUIRE(service.start(0, ""));
        const uint16_t port = service.status().port;
        const Client agent(port);
        agent.send(toolCall(port, "on_main"));
        REQUIRE(waitFor([&] { return service.mainThreadQueue().pending() == 1; }));

        SUBCASE("of the running server") {}
        SUBCASE("of one that was retired before the exit") { service.retire(); }

        CHECK(elapsed([&] { service.stop(); }) < promptly);
        CHECK_FALSE(service.isRunning());
        CHECK_FALSE(service.hasRetired());
        CHECK_FALSE(ran);
    }

    TEST_CASE("VK-1956: a restart ends the event streams, and the next server opens new ones")
    {
        const WinsockScope winsock;
        mcp::McpService service;
        const auto openStream = [&service](const Client& client)
        {
            client.send("GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(service.status().port) +
                        "\r\nAccept: text/event-stream\r\n\r\n");
            return client.readUntil("\r\n\r\n").find("200") != std::string::npos &&
                waitFor([&] { return service.status().eventStreams == 1; });
        };

        REQUIRE(service.start(0, ""));
        const Client first(service.status().port);
        REQUIRE(openStream(first));

        bool restarted = false;
        CHECK(elapsed([&] { restarted = service.start(0, ""); }) < promptly);
        REQUIRE(restarted);
        CHECK(service.status().eventStreams == 0);
        CHECK(first.readUntilClosed().find("0\r\n\r\n") != std::string::npos); // the end of a chunked body
        CHECK(pumpUntilRetiredAreGone(service));

        const Client second(service.status().port);
        REQUIRE(openStream(second));
        service.broadcastNotification(R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})");
        CHECK(second.readUntil("list_changed").find("list_changed") != std::string::npos);
    }
}
