#include <doctest.h>

#include <Import.hpp>
#include <events/EventDispatcher.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <fileops/ImportJobRunner.hpp>
#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <print/Log.hpp>
#include <resource/AssetTypes.hpp>
#include <windows/contentbrowser/FileChangeInbox.hpp>
#include "test_repo_scan_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

// VK-1892: the import dialog and Reimport published ImportCompleted from a detached import thread, and the content
// browser reloaded its file list there while draw() walked it. ImportJobRunner keeps the result until the main
// thread asks for it, and the browser's handlers only note what changed. The imports here are fakes: the runner
// takes the import function as a parameter.

namespace
{
    namespace fs = std::filesystem;
    using controllers::Import;
    using controllers::ImportFileResult;
    using controllers::ImportProgressCallback;
    using controllers::ImportResult;
    using events::EventDispatcher;
    using events::resource::ImportCompletedNotification;
    using events::resource::ImportProgressNotification;
    using events::resource::ImportStartedNotification;
    using importConfig::ImportFiles;
    using threading::CancellationToken;
    using windows::ImportJobRunner;

    // Bounded, so a broken runner fails the test instead of hanging it.
    bool waitUntil(const std::function<bool()>& condition)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!condition())
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    std::vector<ImportFiles> filesNamed(const std::vector<std::string>& paths)
    {
        std::vector<ImportFiles> files;
        for (const std::string& path : paths)
            files.emplace_back(path, importConfig::ImportConfig{});
        return files;
    }

    ImportFileResult written(const std::string& source, const std::string& output, resource::AssetType type)
    {
        ImportFileResult result;
        result.sourcePath = source;
        result.outputPath = output;
        result.assetType = type;
        result.success = true;
        return result;
    }

    // Everything the import notifications said, and on which thread.
    struct ImportListener
    {
        std::vector<std::vector<std::string>> started;
        std::vector<ImportCompletedNotification> completed;
        std::vector<std::thread::id> threads;
        std::function<void()> onCompleted;

        std::mutex progressMutex;
        std::vector<std::pair<std::string, float>> progress;

        events::ScopedSubscription startedSubscription;
        events::ScopedSubscription completedSubscription;
        events::ScopedSubscription progressSubscription;

        ImportListener()
        {
            auto& dispatcher = EventDispatcher::instance();
            startedSubscription = events::ScopedSubscription(dispatcher.subscribe<ImportStartedNotification>(
                [this](const ImportStartedNotification& n)
                {
                    started.push_back(n.files);
                    threads.push_back(std::this_thread::get_id());
                }));
            completedSubscription = events::ScopedSubscription(dispatcher.subscribe<ImportCompletedNotification>(
                [this](const ImportCompletedNotification& n)
                {
                    completed.push_back(n);
                    threads.push_back(std::this_thread::get_id());
                    if (onCompleted)
                        onCompleted();
                }));
            progressSubscription = events::ScopedSubscription(dispatcher.subscribe<ImportProgressNotification>(
                [this](const ImportProgressNotification& n)
                {
                    std::lock_guard<std::mutex> lock(progressMutex);
                    progress.emplace_back(n.currentFile, n.progress);
                }));
        }
        ImportListener(const ImportListener&) = delete;
        ImportListener& operator=(const ImportListener&) = delete;

        // What the editor does once per frame, until `count` imports were announced.
        bool pumpUntil(ImportJobRunner& runner, size_t count)
        {
            return waitUntil([&]
            {
                runner.publishCompleted();
                return completed.size() >= count;
            });
        }
    };

    struct LocationScope
    {
        std::string previous = Import::getLocation();
        ~LocationScope() { Import::setLocation(previous); }
    };

    struct TempFolder
    {
        fs::path dir;

        explicit TempFolder(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
        }
        ~TempFolder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        TempFolder(const TempFolder&) = delete;
        TempFolder& operator=(const TempFolder&) = delete;
    };

    // Comments and whitespace removed.
    std::string repoCode(const char* relativePath)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        std::string code = repo_scan::stripComments(repo_scan::readFile(*root / relativePath));
        REQUIRE_MESSAGE(!code.empty(), relativePath);
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    bool contains(const std::string& code, std::string_view text)
    {
        return code.find(text) != std::string::npos;
    }
}

TEST_SUITE("ImportJobRunner")
{
    TEST_CASE("VK-1892: a finished import is announced by publishCompleted(), once, on the calling thread")
    {
        ImportListener listener;
        std::atomic<bool> returning{false};
        std::thread::id importThread;
        std::string receivedDestination;

        ImportJobRunner runner([&](const std::vector<ImportFiles>& files, std::string_view destination,
                                   ImportProgressCallback progressCallback, CancellationToken::Ptr)
        {
            importThread = std::this_thread::get_id();
            receivedDestination = std::string(destination);
            progressCallback("tank", 1, 2, 0.5f);

            ImportResult result;
            result.fileResults.push_back(written(files[0].path, "C:/game/tank.vfMesh", resource::AssetType::Mesh));
            ImportFileResult failed;
            failed.sourcePath = files[1].path;
            failed.errorMessage = "Failed to process file";
            result.fileResults.push_back(failed);
            result.successCount = 1;
            result.failureCount = 1;
            returning = true;
            return result;
        });

        CHECK_FALSE(runner.isBusy());
        REQUIRE(runner.start(filesNamed({"D:/art/tank.fbx", "D:/art/broken.png"}), "C:/game"));
        CHECK(runner.isBusy());
        REQUIRE(listener.started.size() == 1);
        CHECK(listener.started[0] == std::vector<std::string>{"D:/art/tank.fbx", "D:/art/broken.png"});

        REQUIRE(waitUntil([&] { return returning.load(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(listener.completed.empty()); // the import thread announces nothing
        CHECK(runner.isBusy());

        REQUIRE(listener.pumpUntil(runner, 1));
        CHECK_FALSE(runner.isBusy());
        CHECK((importThread != std::this_thread::get_id()));
        CHECK(receivedDestination == "C:/game");
        REQUIRE(listener.threads.size() == 2); // started, completed
        for (const auto& thread : listener.threads)
            CHECK((thread == std::this_thread::get_id()));

        const auto& results = listener.completed[0].results;
        REQUIRE(results.size() == 2);
        CHECK(results[0].success);
        CHECK(results[0].sourcePath == "D:/art/tank.fbx");
        CHECK(results[0].outputPath == "C:/game/tank.vfMesh");
        CHECK((results[0].assetType == resource::AssetType::Mesh));
        CHECK(results[0].errorMessage.empty());
        CHECK_FALSE(results[1].success);
        CHECK(results[1].sourcePath == "D:/art/broken.png");
        CHECK(results[1].errorMessage == "Failed to process file");

        {
            std::lock_guard<std::mutex> lock(listener.progressMutex);
            REQUIRE(listener.progress.size() == 1);
            CHECK(listener.progress[0].first == "tank");
            CHECK(listener.progress[0].second == doctest::Approx(0.5f));
        }

        runner.publishCompleted();
        CHECK(listener.completed.size() == 1);
    }

    TEST_CASE("VK-1892: browsing during an import moves neither its folder nor the browser's")
    {
        LocationScope restoreLocation;
        ImportListener listener;
        std::atomic<bool> browsed{false};
        std::string receivedDestination;

        ImportJobRunner runner([&](const std::vector<ImportFiles>&, std::string_view destination,
                                   ImportProgressCallback, CancellationToken::Ptr)
        {
            waitUntil([&] { return browsed.load(); });
            receivedDestination = std::string(destination);
            return ImportResult{};
        });

        Import::setLocation("C:/game/models");
        REQUIRE(runner.start(filesNamed({"D:/art/tank.fbx"}), Import::getLocation()));
        Import::setLocation("C:/game/audio");
        browsed = true;

        REQUIRE(listener.pumpUntil(runner, 1));
        CHECK(receivedDestination == "C:/game/models");
        CHECK(Import::getLocation() == "C:/game/audio");
    }

    TEST_CASE("VK-1892: an import that throws still completes, with every file failed")
    {
        ImportListener listener;
        ImportJobRunner runner([](const std::vector<ImportFiles>& files, std::string_view,
                                  ImportProgressCallback, CancellationToken::Ptr) -> ImportResult
        {
            if (files.size() == 2)
                throw std::runtime_error("disk full");
            throw 42;
        });

        REQUIRE(runner.start(filesNamed({"a.png", "b.png"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 1));
        const auto& results = listener.completed[0].results;
        REQUIRE(results.size() == 2);
        CHECK(results[0].sourcePath == "a.png");
        CHECK(results[1].sourcePath == "b.png");
        for (const auto& result : results)
        {
            CHECK_FALSE(result.success);
            CHECK(result.errorMessage == "disk full");
        }

        REQUIRE(runner.start(filesNamed({"c.png"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 2));
        REQUIRE(listener.completed[1].results.size() == 1);
        CHECK(listener.completed[1].results[0].sourcePath == "c.png");
        CHECK_FALSE(listener.completed[1].results[0].success);
        CHECK_FALSE(listener.completed[1].results[0].errorMessage.empty());
    }

    TEST_CASE("VK-1892: overlapping imports complete one by one, and only the last one ends the busy state")
    {
        ImportListener listener;
        std::atomic<bool> releaseSlow{false};
        ImportJobRunner runner([&](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                   CancellationToken::Ptr)
        {
            if (files[0].path == "slow.fbx")
                waitUntil([&] { return releaseSlow.load(); });
            ImportResult result;
            result.fileResults.push_back(written(files[0].path, files[0].path + ".out", resource::AssetType::Mesh));
            result.successCount = 1;
            return result;
        });

        REQUIRE(runner.start(filesNamed({"slow.fbx"}), "C:/game"));
        REQUIRE(runner.start(filesNamed({"quick.fbx"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 1));
        REQUIRE(listener.completed.size() == 1);
        CHECK(listener.completed[0].results[0].sourcePath == "quick.fbx");
        CHECK(runner.isBusy()); // greyed-out Reimport: the slow one still runs

        // Saving a material instance publishes this without any import.
        EventDispatcher::instance().publish(ImportCompletedNotification{});
        CHECK(runner.isBusy());

        releaseSlow = true;
        REQUIRE(listener.pumpUntil(runner, 3));
        CHECK(listener.completed[2].results[0].sourcePath == "slow.fbx");
        CHECK_FALSE(runner.isBusy());
    }

    TEST_CASE("VK-1892: a subscriber may start the next import")
    {
        ImportListener listener;
        ImportJobRunner runner([](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                  CancellationToken::Ptr)
        {
            ImportResult result;
            result.fileResults.push_back(written(files[0].path, files[0].path, resource::AssetType::Texture));
            result.successCount = 1;
            return result;
        });
        listener.onCompleted = [&]
        {
            if (listener.completed.size() == 1)
                CHECK(runner.start(filesNamed({"second.png"}), "C:/game"));
        };

        REQUIRE(runner.start(filesNamed({"first.png"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 1));
        CHECK(listener.completed.size() == 1); // the new one waits for a later frame
        CHECK(runner.isBusy());

        REQUIRE(listener.pumpUntil(runner, 2));
        CHECK(listener.completed[1].results[0].sourcePath == "second.png");
        CHECK_FALSE(runner.isBusy());
    }

    TEST_CASE("VK-1892: shutdown() cancels a running import, waits for it, announces nothing and refuses new ones")
    {
        ImportListener listener;
        std::atomic<bool> running{false};
        std::atomic<bool> sawCancel{false};
        std::atomic<bool> finished{false};
        const auto agentImport = Import::createCancelToken(); // one of the MCP server's
        ImportJobRunner runner([&](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                   CancellationToken::Ptr cancelToken)
        {
            if (files[0].path == "long.fbx")
            {
                running = true;
                sawCancel = waitUntil([&] { return cancelToken->isCancelled(); });
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            finished = true;
            return ImportResult{};
        });

        // One that is done but not announced yet, one that is running.
        REQUIRE(runner.start(filesNamed({"done.png"}), "C:/game"));
        REQUIRE(waitUntil([&] { return finished.load(); }));
        finished = false;
        REQUIRE(runner.start(filesNamed({"long.fbx"}), "C:/game"));
        REQUIRE(waitUntil([&] { return running.load(); }));

        runner.shutdown();
        CHECK(sawCancel);
        CHECK(finished); // it waited for the import
        CHECK_FALSE(runner.isBusy());
        CHECK_FALSE(agentImport->isCancelled()); // only its own imports

        CHECK_FALSE(runner.start(filesNamed({"late.png"}), "C:/game"));
        runner.publishCompleted();
        CHECK(listener.completed.empty());
        CHECK(listener.started.size() == 2);
    }

    // start() used to clear the one cancel flag of the process, and with it the cancel of a running import.
    TEST_CASE("VK-1901: starting an import does not bring back the cancelled one before it")
    {
        ImportListener listener;
        std::atomic<bool> firstRuns{false};
        std::atomic<bool> secondRan{false};
        std::atomic<bool> firstCancelled{false};
        std::atomic<bool> secondCancelled{true};
        ImportJobRunner runner([&](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                   CancellationToken::Ptr cancelToken)
        {
            if (files[0].path == "first.fbx")
            {
                firstRuns = true;
                waitUntil([&] { return secondRan.load(); });
                firstCancelled = cancelToken->isCancelled();
            }
            else
            {
                secondCancelled = cancelToken->isCancelled();
                secondRan = true;
            }
            return ImportResult{};
        });

        REQUIRE(runner.start(filesNamed({"first.fbx"}), "C:/game"));
        REQUIRE(waitUntil([&] { return firstRuns.load(); }));
        Import::requestCancel();
        REQUIRE(runner.start(filesNamed({"second.fbx"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 2));
        CHECK(firstCancelled);
        CHECK_FALSE(secondCancelled);
    }

    // The progress window sends the user to the Console.
    TEST_CASE("VK-1903: the Console says why each file failed")
    {
        ImportListener listener;
        ImportJobRunner runner([](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                  CancellationToken::Ptr) -> ImportResult
        {
            if (files.size() == 1)
                throw std::runtime_error("reason three");
            ImportResult result;
            for (const char* reason : {"reason one", "reason two"})
            {
                ImportFileResult failed;
                failed.sourcePath = files[0].path;
                failed.errorMessage = reason;
                result.fileResults.push_back(failed);
            }
            result.fileResults.push_back(written(files[0].path, "C:/game/tank.vfMesh", resource::AssetType::Mesh));
            ImportFileResult cancelled;
            cancelled.sourcePath = files[1].path;
            cancelled.errorMessage = std::string(controllers::kImportCancelled);
            cancelled.cancelled = true;
            result.fileResults.push_back(cancelled);
            return result;
        });

        const uint64_t first = util::logSequenceCounter.load();
        REQUIRE(runner.start(filesNamed({"tank.fbx", "late.fbx"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 1));
        REQUIRE(runner.start(filesNamed({"crash.fbx"}), "C:/game"));
        REQUIRE(listener.pumpUntil(runner, 2));

        std::vector<std::string> errors;
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const util::LogEntry& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= first && entry.level == util::LogLevel::Error &&
                    contains(entry.message, " failed: reason "))
                    errors.push_back(entry.message);
            }
        }
        REQUIRE(errors.size() == 3);
        CHECK(contains(errors[0], "tank.fbx failed: reason one"));
        CHECK(contains(errors[1], "tank.fbx failed: reason two"));
        CHECK(contains(errors[2], "crash.fbx failed: reason three"));

        CHECK(contains(repoCode("VFEngine/mcp/tools/ImportAnnouncer.cpp"),
                       "vfLogError(\"Importof{}failed:{}\",fileResult.sourcePath,fileResult.errorMessage);"));
        CHECK(contains(repoCode("VFEngine/mcp/tools/AssetTools.cpp"), "announceImportCompleted(context,result)"));
    }

    // An import swaps its outputs only after prepareCommit() accepted all of them, so a full disk must show up there.
    TEST_CASE("VK-1903: a writer flushes before the first swap")
    {
        const std::string writer = repoCode("VFEngine/utilities/resource/AtomicFileWriter.cpp");
        const size_t prepare = writer.find("boolAtomicFileWriter::prepareCommit()");
        const size_t commit = writer.find("boolAtomicFileWriter::commit()");
        const size_t flush = writer.find("FlushFileBuffers(file)");
        REQUIRE(prepare != std::string::npos);
        REQUIRE(commit != std::string::npos);
        CHECK(prepare < flush);
        CHECK(flush < commit);
        CHECK(writer.find("FlushFileBuffers", commit) == std::string::npos);
    }

    // Two runs on one mesh overlap for microseconds, so test_mesh_fracturer alone would rarely notice a missing lock.
    TEST_CASE("VK-1844: imports swap an asset and rewrite its .vfmeta one after the other")
    {
        const std::string scope = repoCode("VFEngine/import/types/ImportFileScope.cpp");
        const size_t commit = scope.find("ImportFileScope::commit()");
        REQUIRE(commit != std::string::npos);
        const size_t commitLock = scope.find("constautolock=lockImportOutputs();", commit);
        const size_t firstCheck = scope.find("findObstacle(outputs)", commit);
        const size_t firstSwap = scope.find("output.commit()", commit);
        REQUIRE(firstSwap != std::string::npos);
        CHECK(commitLock < firstCheck);
        CHECK(firstCheck < firstSwap);

        // VK-1956: the .vfmeta is written by an action of that commit, so it must not take the lock again.
        const std::string import = repoCode("VFEngine/import/controllers/Import.cpp");
        const size_t sidecar = import.find("voidwriteVfMeta(");
        const size_t recorder = import.find("voidrecordOutputs(", sidecar);
        const size_t afterRecorder = import.find("handleFileSuccess(", recorder);
        REQUIRE(sidecar != std::string::npos);
        REQUIRE(recorder != std::string::npos);
        REQUIRE(afterRecorder != std::string::npos);
        CHECK_FALSE(contains(import.substr(sidecar, recorder - sidecar), "lockImportOutputs"));
        CHECK(contains(import.substr(recorder, afterRecorder - recorder), "scope.afterCommit(output.path,"));

        const std::string pipeline = repoCode("VFEngine/import/pipeline/Pipeline.cpp");
        const size_t recorded = pipeline.find("recordOutputs(context,scope);");
        REQUIRE(recorded != std::string::npos);
        CHECK(recorded < pipeline.find("scope.commit()"));

        // The editor's tools that rewrite a part of an asset: they read the old file first.
        for (const char* writer : {"MeshSocketWriter", "MeshIKChainWriter", "AnimationEventWriter"})
        {
            CAPTURE(writer);
            const std::string code = repoCode((std::string("VFEngine/import/types/") + writer + ".cpp").c_str());
            const size_t save = code.find(std::string("bool") + writer + "::save");
            REQUIRE(save != std::string::npos);
            CHECK(code.find("constautolock=lockImportOutputs();", save) < code.find("std::filesystem::exists(", save));
        }
    }

    TEST_CASE("VK-1901: the editor and the MCP server cancel by token, and VK-1903: no importer truncates an asset")
    {
        for (const char* file : {"VFEngine/import/controllers/Import.hpp", "VFEngine/import/controllers/Import.cpp",
                                 "VFEngine/editor/fileops/ImportJobRunner.hpp", "VFEngine/mcp/tools/AssetTools.cpp",
                                 "VFEngine/editor/mcp/EditorMcpHost.cpp"})
        {
            CAPTURE(file);
            CHECK_FALSE(contains(repoCode(file), "resetCancellation"));
        }

        const std::string window = repoCode("VFEngine/editor/windows/import/ImportProgressWindow.cpp");
        CHECK(contains(window, "controllers::Import::requestCancel();"));
        CHECK(contains(window, "ImportJobRunner::instance().isBusy()||controllers::Import::isImporting()"));

        // An import that starts while a cancelled one still runs can be cancelled too.
        const size_t startHandler = window.find("startToken=dispatcher.subscribe");
        const size_t progressHandler = window.find("progressToken=dispatcher.subscribe");
        REQUIRE(startHandler != std::string::npos);
        REQUIRE(progressHandler != std::string::npos);
        const size_t cleared = window.find("cancelling=false;", startHandler);
        CHECK(cleared < progressHandler);

        // Before the first wait for the main thread, so that an editor that shuts down finds the token.
        const std::string tools = repoCode("VFEngine/mcp/tools/AssetTools.cpp");
        const size_t import = tools.find("tool.name=\"assets_import\";");
        REQUIRE(import != std::string::npos);
        const size_t token = tools.find("controllers::Import::createCancelToken();", import);
        REQUIRE(token != std::string::npos);
        CHECK(token < tools.find("context.runOnMain(", import));
        CHECK(contains(tools, "{\"cancelledCount\",result.cancelledCount}"));

        for (const char* file : {"VFEngine/import/types/Mesh.cpp", "VFEngine/import/types/FracturedMeshWriter.cpp",
                                 "VFEngine/import/types/Animation.cpp",
                                 "VFEngine/import/types/Texture.cpp", "VFEngine/import/types/Audio.cpp",
                                 "VFEngine/import/types/FontSerializer.cpp",
                                 "VFEngine/import/types/BRDFLUTExporter.cpp",
                                 "VFEngine/import/types/MeshSocketWriter.cpp",
                                 "VFEngine/import/types/MeshIKChainWriter.cpp",
                                 "VFEngine/import/types/AnimationEventWriter.cpp",
                                 "VFEngine/utilities/asset/AssetMetadataSerializer.cpp",
                                 "VFEngine/utilities/procedural/writer/VFImageWriter.cpp",
                                 "VFEngine/utilities/imageprocessing/writer/ImageWriter.cpp"})
        {
            CAPTURE(file);
            const std::string code = repoCode(file);
            CHECK_FALSE(contains(code, "std::ofstreamoutFile("));
            CHECK_FALSE(contains(code, "std::ofstreamfile("));
        }
    }

    // The image writers live in DLLs whose log reaches no console.
    TEST_CASE("VK-1903: a tool window shows and logs why its export failed")
    {
        for (const char* file : {"VFEngine/editor/windows/procedural/HeightmapGeneratorWindow.cpp",
                                 "VFEngine/editor/windows/imageprocessing/BackgroundRemovalWindow.cpp"})
        {
            CAPTURE(file);
            const std::string code = repoCode(file);
            CHECK(contains(code, "path,&error))"));
            CHECK(contains(code, "exportStatusMessage=\"Exportfailed:\"+error;vfLogError("));
        }
        CHECK(contains(repoCode("VFEngine/editor/handlers/HeightmapGenerationHandler.cpp"),
                       "tempPath.string(),&error))returnerror;"));
    }

    TEST_CASE("VK-1892: nothing to import starts nothing")
    {
        ImportListener listener;
        ImportJobRunner runner([](const std::vector<ImportFiles>&, std::string_view, ImportProgressCallback,
                                  CancellationToken::Ptr)
        {
            return ImportResult{};
        });
        CHECK_FALSE(runner.start({}, "C:/game"));
        CHECK_FALSE(runner.isBusy());
        CHECK(listener.started.empty());
    }

    // The JobSystem registers the importing thread in one of its 8 external slots and frees the slot from a
    // thread_local destructor, so a pooled (std::async) thread would keep it after the import.
    TEST_CASE("VK-1892: the import thread has ended when its import is announced")
    {
        struct ThreadEnd
        {
            std::atomic<int>* counter = nullptr;
            ~ThreadEnd()
            {
                if (counter)
                    ++*counter;
            }
        };

        std::atomic<int> endedThreads{0};
        std::vector<int> endedWhenAnnounced;
        ImportListener listener;
        listener.onCompleted = [&] { endedWhenAnnounced.push_back(endedThreads.load()); };

        ImportJobRunner runner([&endedThreads](const std::vector<ImportFiles>&, std::string_view,
                                               ImportProgressCallback, CancellationToken::Ptr)
        {
            thread_local ThreadEnd threadEnd;
            threadEnd.counter = &endedThreads;
            return ImportResult{};
        });

        for (size_t import = 1; import <= 3; ++import)
        {
            REQUIRE(runner.start(filesNamed({"a.png"}), "C:/game"));
            REQUIRE(listener.pumpUntil(runner, import));
        }
        CHECK(endedWhenAnnounced == std::vector<int>{1, 2, 3});
    }

    TEST_CASE("VK-1892: a reimported mesh is announced for reload in the frame that announces its import")
    {
        const TempFolder folder("VertexForge_VK1892_Reload");
        const std::string mesh = (folder.dir / "tank.vfMesh").generic_string();
        std::ofstream(fs::path(mesh), std::ios::binary) << "asset";

        services::AssetLifecycleServiceImpl lifecycle;
        lifecycle.registerEventHandlers();
        std::vector<std::string> reloaded;
        const events::ScopedSubscription reloadSubscription(
            EventDispatcher::instance().subscribe<events::lifecycle::AssetReloadedNotification>(
                [&](const events::lifecycle::AssetReloadedNotification& n)
                {
                    reloaded.push_back(fs::path(n.path).filename().string());
                }));

        ImportListener listener;
        std::atomic<bool> returning{false};
        ImportJobRunner runner([&](const std::vector<ImportFiles>& files, std::string_view, ImportProgressCallback,
                                   CancellationToken::Ptr)
        {
            ImportResult result;
            result.fileResults.push_back(written(files[0].path, mesh, resource::AssetType::Mesh));
            result.successCount = 1;
            returning = true;
            return result;
        });

        REQUIRE(runner.start(filesNamed({"D:/art/tank.fbx"}), folder.dir.string()));
        REQUIRE(waitUntil([&] { return returning.load(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        lifecycle.update(0.0f);
        CHECK(reloaded.empty()); // finished, not announced yet

        REQUIRE(listener.pumpUntil(runner, 1));
        lifecycle.update(0.0f);
        CHECK(reloaded == std::vector<std::string>{"tank.vfMesh"});
    }

    TEST_CASE("VK-1892: Import::isImporting() covers an import nobody announced, like the MCP server's")
    {
        // The real pipeline: a missing source fails in its first stage. The shutdown leaves the process as the
        // JobSystem tests do; the next import initializes it again.
        struct ImportScope
        {
            ~ImportScope() { Import::shutdown(); }
        } importScope;

        std::atomic<bool> importingInside{false};
        const TempFolder folder("VertexForge_VK1892_Importing");
        CHECK_FALSE(Import::isImporting());
        const ImportResult result = Import::importFilesInto(
            filesNamed({(folder.dir / "missing.png").string()}), folder.dir.string(),
            [&](std::string_view, uint32_t, uint32_t, float)
            {
                if (Import::isImporting())
                    importingInside = true;
            });
        CHECK(result.failureCount == 1);
        CHECK(importingInside);
        CHECK_FALSE(Import::isImporting());
    }

    TEST_CASE("VK-1892: the content browser takes the noted file changes in one go")
    {
        windows::FileChangeInbox inbox;
        CHECK_FALSE(inbox.take().reload);

        inbox.folderChanged();
        auto changes = inbox.take();
        CHECK(changes.reload);
        CHECK_FALSE(changes.clearSelection);
        CHECK_FALSE(changes.allThumbnails);
        CHECK(changes.thumbnails.empty());

        // A saved asset keeps the selection; a moved or deleted one does not.
        inbox.fileSaved("C:/game/a.vfMat");
        changes = inbox.take();
        CHECK(changes.reload);
        CHECK_FALSE(changes.clearSelection);
        CHECK(changes.thumbnails == std::unordered_set<std::string>{"C:/game/a.vfMat"});

        // Many files, several threads: one take() has them all.
        std::vector<std::thread> workers;
        for (int worker = 0; worker < 4; ++worker)
        {
            workers.emplace_back([&inbox, worker]
            {
                for (int i = 0; i < 100; ++i)
                    inbox.fileGone(std::to_string(worker) + "/" + std::to_string(i));
            });
        }
        for (auto& worker : workers)
            worker.join();
        changes = inbox.take();
        CHECK(changes.reload);
        CHECK(changes.clearSelection);
        CHECK_FALSE(changes.allThumbnails);
        CHECK(changes.thumbnails.size() == 400);

        inbox.batchCompleted();
        changes = inbox.take();
        CHECK(changes.reload);
        CHECK(changes.clearSelection);
        CHECK(changes.allThumbnails);

        changes = inbox.take();
        CHECK_FALSE(changes.reload);
        CHECK_FALSE(changes.clearSelection);
        CHECK_FALSE(changes.allThumbnails);
        CHECK(changes.thumbnails.empty());
    }

    TEST_CASE("VK-1892: the editor imports only through the runner, announced and shut down in the right place")
    {
        for (const char* file : {"VFEngine/editor/windows/import/ImportModalDialog.cpp",
                                 "VFEngine/editor/windows/contentbrowser/ContentBrowserReimport.cpp"})
        {
            CAPTURE(file);
            const std::string code = repoCode(file);
            CHECK(contains(code, "ImportJobRunner::instance().start("));
            CHECK_FALSE(contains(code, "std::thread"));
            CHECK_FALSE(contains(code, ".detach("));
            CHECK_FALSE(contains(code, "Import::setLocation("));
            CHECK_FALSE(contains(code, "ImportCompletedNotification"));
        }

        const std::string handler = repoCode("VFEngine/editor/handlers/EditorHandler.cpp");
        const size_t announce = handler.find("ImportJobRunner::instance().publishCompleted();");
        const size_t drain = handler.find("mcpHost->drain();");
        const size_t execute = handler.find("frameTaskGraph->execute();");
        REQUIRE(announce != std::string::npos);
        REQUIRE(drain != std::string::npos);
        REQUIRE(execute != std::string::npos);
        CHECK(announce < drain);
        CHECK(drain < execute);

        const size_t stopMcp = handler.find("mcpHost->shutdown();");
        const size_t stopRunner = handler.find("ImportJobRunner::instance().shutdown();");
        const size_t stopImport = handler.find("controllers::Import::shutdown();");
        const size_t closeWindows = handler.find("windowImguiHandler->cleanUp();");
        REQUIRE(stopMcp != std::string::npos);
        REQUIRE(stopRunner != std::string::npos);
        REQUIRE(stopImport != std::string::npos);
        REQUIRE(closeWindows != std::string::npos);
        CHECK(stopMcp < stopRunner);
        CHECK(stopRunner < stopImport);
        CHECK(stopImport < closeWindows);
    }

    TEST_CASE("VK-1892: the content browser's file handlers only note the change")
    {
        const std::string browser = repoCode("VFEngine/editor/windows/contentbrowser/ContentBrowser.cpp");
        for (const char* token : {"importCompletedToken", "assetSavedToken", "fileMovedToken", "fileDeletedToken",
                                  "batchCompletedToken"})
        {
            CAPTURE(token);
            const size_t begin = browser.find(std::string(token) + "=dispatcher.subscribe<");
            REQUIRE(begin != std::string::npos);
            const size_t end = browser.find("});", begin);
            REQUIRE(end != std::string::npos);
            const std::string body = browser.substr(begin, end - begin);
            CHECK(contains(body, "fileChanges."));
            CHECK_FALSE(contains(body, "loadDirectory("));
            CHECK_FALSE(contains(body, "thumbnailCache"));
            CHECK_FALSE(contains(body, "clearSelection("));
            CHECK_FALSE(contains(body, "currentPath"));
        }

        const size_t draw = browser.find("voidContentBrowser::draw(){");
        REQUIRE(draw != std::string::npos);
        const size_t apply = browser.find("applyFileChanges();", draw);
        const size_t thumbnails = browser.find("thumbnailCache.update();", draw);
        REQUIRE(apply != std::string::npos);
        REQUIRE(thumbnails != std::string::npos);
        CHECK(apply < thumbnails);

        // Reimport asks whether an import runs instead of tracking the notifications.
        CHECK(contains(browser, "ImportJobRunner::instance().isBusy()||controllers::Import::isImporting()"));
        CHECK_FALSE(contains(browser, "ImportStartedNotification"));
    }
}
