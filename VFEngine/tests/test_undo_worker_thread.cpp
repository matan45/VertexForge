#include <doctest.h>

#include "impl/editor/UndoRedoServiceImpl.hpp"

#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// A file operation runs on a job and used to push into the same undo stacks as the main thread, without a lock.
// Its open batch also swallowed the edits made on the main thread meanwhile.

namespace
{
    class NamedCommand : public services::IUndoableCommand
    {
    private:
        std::string name;
        std::vector<std::string>& undone;

    public:
        NamedCommand(std::string commandName, std::vector<std::string>& undoLog)
            : name(std::move(commandName)), undone(undoLog)
        {
        }

        void execute() override {}
        void undo() override { undone.push_back(name); }
        std::string getDescription() const override { return name; }
        size_t getMemoryFootprint() const override { return 1; }
    };

    struct History
    {
        services::UndoRedoServiceImpl service;
        std::vector<std::string> undone;

        void push(const char* name) { service.pushCommand(std::make_unique<NamedCommand>(name, undone)); }

        // What one Ctrl+Z reverts.
        std::vector<std::string> undoOnce()
        {
            undone.clear();
            service.undo();
            return undone;
        }
    };

    using Names = std::vector<std::string>;

    template <typename Fn>
    void onWorker(Fn&& fn)
    {
        std::thread(std::forward<Fn>(fn)).join();
    }
}

TEST_SUITE("UndoWorkerThread")
{
    TEST_CASE("an edit made while a file operation runs stays out of its batch")
    {
        History history;
        history.push("before");
        onWorker([&]
        {
            history.service.beginBatch("Move 2 items");
            history.push("file 1");
        });
        // The operation is still running (its thread is gone here, its batch is not).
        history.push("edit");

        CHECK(history.undoOnce() == Names{"edit"}); // it waited in the open batch
        CHECK(history.undoOnce() == Names{"before"});
        CHECK(history.undoOnce().empty());
    }

    TEST_CASE("a file operation is one entry, in the order it finished")
    {
        History history;
        onWorker([&]
        {
            history.service.beginBatch("Move 2 items");
            history.push("file 1");
            history.push("file 2");
            history.service.endBatch();
            history.push("file 3"); // a single file has no batch
        });
        history.push("edit");

        CHECK(history.service.getHistoryStats().undoCount == 3);
        CHECK(history.service.getHistoryStats().totalBytes == 4);
        CHECK(history.undoOnce() == Names{"edit"});
        CHECK(history.undoOnce() == Names{"file 3"});
        CHECK(history.service.getUndoDescription() == "Move 2 items");
        CHECK(history.undoOnce() == Names{"file 2", "file 1"});
        CHECK(history.undoOnce().empty());
    }

    TEST_CASE("a file operation does not join or end the main thread's batch")
    {
        History history;
        history.service.beginBatch("Move 2 entities");
        history.push("entity 1");
        onWorker([&]
        {
            history.service.beginBatch("Copy 2 items");
            history.push("file 1");
            history.push("file 2");
            history.service.endBatch();
        });
        history.push("entity 2");
        history.service.endBatch();

        CHECK(history.undoOnce() == Names{"entity 2", "entity 1"});
        CHECK(history.undoOnce() == Names{"file 2", "file 1"});
        CHECK(history.undoOnce().empty());
    }

    TEST_CASE("undo and redo see an operation that has just finished")
    {
        History history;
        history.push("edit");
        REQUIRE(history.service.undo());
        REQUIRE(history.service.canRedo());

        onWorker([&] { history.push("file"); });
        CHECK_FALSE(history.service.redo()); // a new entry ends the redo chain, as on the main thread
        CHECK(history.undoOnce() == Names{"file"});
        CHECK(history.undoOnce().empty());
    }

    TEST_CASE("clear drops what has finished and keeps a running operation in one entry")
    {
        History history;
        onWorker([&] { history.push("finished"); });

        std::promise<void> running;
        std::promise<void> cleared;
        std::thread operation([&]
        {
            history.service.beginBatch("Move 2 items");
            history.push("file 1");
            running.set_value();
            cleared.get_future().wait();
            history.push("file 2");
            history.service.endBatch();
            history.service.beginBatch("Move 0 items");
            history.service.endBatch(); // nothing in it, no entry
        });
        running.get_future().wait();
        history.service.clear(); // another scene was opened
        cleared.set_value();
        operation.join();

        CHECK(history.undoOnce() == Names{"file 2", "file 1"});
        CHECK(history.undoOnce().empty());
    }
}
