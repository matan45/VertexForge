#include <doctest.h>

#include "dispatch/MainThreadQueue.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "tools/ImportAnnouncer.hpp"

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

// VK-1844: how assets_import and destruction_fracture_mesh tell the editor what they wrote.

namespace
{
    using namespace std::chrono_literals;
    using events::resource::ImportCompletedNotification;
    using mcp::tools::AnnouncedImport;
    using mcp::tools::announceImportCompleted;

    struct CompletedListener
    {
        std::vector<ImportCompletedNotification> heard;
        std::vector<std::thread::id> threads;
        events::ScopedSubscription subscription{
            events::EventDispatcher::instance().subscribe<ImportCompletedNotification>(
                [this](const ImportCompletedNotification& notification)
                {
                    heard.push_back(notification);
                    threads.push_back(std::this_thread::get_id());
                })};
    };

    controllers::ImportResult importOf(const std::string& name)
    {
        controllers::ImportResult result;
        controllers::ImportFileResult written;
        written.success = true;
        written.sourcePath = "C:/models/" + name + ".fbx";
        written.outputPath = "C:/game/" + name + ".vfMesh";
        written.assetType = resource::AssetType::Mesh;
        controllers::ImportFileResult cancelled;
        cancelled.sourcePath = "C:/models/late.fbx";
        cancelled.errorMessage = std::string(controllers::kImportCancelled);
        cancelled.cancelled = true;
        result.fileResults = {written, cancelled};
        return result;
    }

    void checkIsImportOf(const std::string& name, const std::vector<services::ImportResult>& results)
    {
        REQUIRE(results.size() == 2);
        CHECK(results[0].success);
        CHECK(results[0].sourcePath == "C:/models/" + name + ".fbx");
        CHECK(results[0].outputPath == "C:/game/" + name + ".vfMesh");
        CHECK(results[0].assetType == resource::AssetType::Mesh);
        CHECK_FALSE(results[1].success);
        CHECK(results[1].errorMessage == controllers::kImportCancelled);
    }
}

TEST_SUITE("McpImportAnnouncer")
{
    TEST_CASE("an import the main thread was too busy for is announced later, once and in order")
    {
        CompletedListener listener;
        mcp::MainThreadQueue queue;

        std::async(std::launch::async, [&queue]()
        {
            const mcp::tools::ToolContext context{queue};
            for (const char* name : {"crate", "barrel"})
            {
                const AnnouncedImport announced = announceImportCompleted(context, importOf(name), 1ms);
                CHECK_FALSE(announced.notified);
                checkIsImportOf(name, announced.results);
            }
        }).get();
        CHECK(listener.heard.empty());

        CHECK(queue.drain(5000ms) == 2);
        REQUIRE(listener.heard.size() == 2);
        checkIsImportOf("crate", listener.heard[0].results);
        checkIsImportOf("barrel", listener.heard[1].results);
        CHECK(listener.threads[0] == std::this_thread::get_id());

        CHECK(queue.drain(5000ms) == 0);
        CHECK(listener.heard.size() == 2);
    }

    TEST_CASE("the reply waits for the announcement")
    {
        CompletedListener listener;
        mcp::MainThreadQueue queue;

        auto tool = std::async(std::launch::async, [&queue]()
        {
            return announceImportCompleted(mcp::tools::ToolContext{queue}, importOf("crate"));
        });
        while (tool.wait_for(1ms) != std::future_status::ready)
        {
            queue.drain(8ms);
        }

        CHECK(tool.get().notified);
        REQUIRE(listener.heard.size() == 1);
        checkIsImportOf("crate", listener.heard[0].results);
        CHECK(listener.threads[0] == std::this_thread::get_id());
    }

    TEST_CASE("a server that stops lets the tool go")
    {
        CompletedListener listener;
        mcp::MainThreadQueue queue;

        auto tool = std::async(std::launch::async, [&queue]()
        {
            return announceImportCompleted(mcp::tools::ToolContext{queue}, importOf("crate"), 60s);
        });
        while (queue.pending() == 0)
        {
            std::this_thread::sleep_for(1ms);
        }
        queue.shutdown();
        REQUIRE(tool.wait_for(10s) == std::future_status::ready);
        CHECK_FALSE(tool.get().notified);

        CHECK_FALSE(announceImportCompleted(mcp::tools::ToolContext{queue}, importOf("barrel"), 60s).notified);
        CHECK(listener.heard.empty());
    }
}
