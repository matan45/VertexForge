#include <doctest.h>

#include <asset/AssetRef.hpp>
#include <config/Config.hpp>
#include <cpumem/CpuMemoryManager.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <resource/AtomicFileWriter.hpp>
#include <resource/CancellationToken.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/ResourceLoadScheduler.hpp>
#include <resource/ResourceManager.hpp>
#include <threading/JobSystem.hpp>

#include "test_repo_scan_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// VK-1939: a caller who joins a load in flight can poll its future, and pulls the load forward.
// VK-1942: a load the scheduler drops answers its callers, and its asset can be loaded again.
namespace
{
    namespace fs = std::filesystem;
    using resource::LoadHint;
    using resource::LoadImportance;
    using resource::ResourceLoadScheduler;
    using resource::ResourceManager;
    using Image = std::shared_ptr<resource::TextureData>;
    using Result = std::future<Image>;

    // Only a failing case ever waits this long
    constexpr auto kDeadline = std::chrono::seconds(20);

    // One uncompressed mip of size x size.
    std::string imageBytes(uint32_t size)
    {
        namespace endian = resource::endian;
        const uint32_t bytes = size * size * 4u;
        std::ostringstream out(std::ios::binary);
        endian::writeLE<uint8_t>(out, static_cast<uint8_t>(resource::FileType::TEXTURE));
        endian::writeLE<uint32_t>(out, AssetFormatVersion::major);
        endian::writeLE<uint32_t>(out, AssetFormatVersion::minor);
        endian::writeLE<uint32_t>(out, AssetFormatVersion::patch);
        endian::writeLE<uint32_t>(out, size); // width
        endian::writeLE<uint32_t>(out, size); // height
        endian::writeLE<uint32_t>(out, 4u);   // channels
        endian::writeLE<uint32_t>(out, 1u);   // mip levels
        endian::writeLE<uint8_t>(out, static_cast<uint8_t>(resource::TextureCompressionFormat::Uncompressed));
        endian::writeLE<uint32_t>(out, size);
        endian::writeLE<uint32_t>(out, size);
        endian::writeLE<uint32_t>(out, bytes);
        return out.str() + std::string(bytes, '\0');
    }

    struct ImageFolder
    {
        fs::path dir;

        // Two test runs may go at once, and the cases below would read each other's images.
        explicit ImageFolder(const std::string& name)
            : dir(fs::temp_directory_path() / (name + "_" + std::to_string(std::random_device{}())))
        {
            fs::create_directories(dir);
        }
        ~ImageFolder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        ImageFolder(const ImageFolder&) = delete;
        ImageFolder& operator=(const ImageFolder&) = delete;

        fs::path pathOf(const std::string& name) const { return dir / (name + ".vfImage"); }

        bool write(const std::string& name, uint32_t size) const
        {
            resource::AtomicFileWriter writer(pathOf(name));
            writer.stream() << imageBytes(size);
            return writer.commit();
        }

        asset::AssetRef add(const std::string& name, uint32_t size) const
        {
            REQUIRE(write(name, size));
            auto ref = asset::AssetRef::fromPath(pathOf(name).generic_string());
            REQUIRE(ref.isValid());
            REQUIRE_FALSE(ref.resolve().empty()); // it caches without a lock, and threads get copies of the ref
            return ref;
        }
    };

    // Pumps until nothing is queued or running. Two quiet pumps, as a load may end between a pump and the stats.
    bool settle()
    {
        auto& scheduler = ResourceLoadScheduler::instance();
        const auto deadline = std::chrono::steady_clock::now() + kDeadline;
        for (int quiet = 0; quiet < 2;)
        {
            if (std::chrono::steady_clock::now() > deadline) return false;
            scheduler.pump();
            const resource::SchedulerStats stats = scheduler.getStats();
            const bool idle = stats.pendingCount == 0 && stats.inFlightCount == 0 && stats.completedThisFrame == 0;
            quiet = idle ? quiet + 1 : 0;
            std::this_thread::yield();
        }
        return true;
    }

    // The JobSystem and the scheduler with so many slots, and everything put back at the end of the case.
    struct SchedulerScope
    {
        ResourceLoadScheduler& scheduler = ResourceLoadScheduler::instance();
        memory::CpuMemoryManager& cpuMemory = memory::CpuMemoryManager::instance();
        const uint64_t budgetBefore = cpuMemory.budget();

        explicit SchedulerScope(uint32_t slots, uint32_t queueSize = 256)
        {
            threading::JobSystem::instance().init();
            scheduler.init({});
            REQUIRE(settle()); // whatever the other cases left behind
            configure(slots, queueSize);
        }
        ~SchedulerScope()
        {
            cpuMemory.setBudget(budgetBefore);
            scheduler.init({});
            settle();
            threading::JobSystem::instance().shutdown();
        }
        SchedulerScope(const SchedulerScope&) = delete;
        SchedulerScope& operator=(const SchedulerScope&) = delete;

        void configure(uint32_t slots, uint32_t queueSize = 256)
        {
            resource::ResourceSchedulerConfig config;
            config.maxConcurrentLoads = slots;
            config.maxQueueSize = queueSize;
            scheduler.init(config);
        }

        // Lets the held loads run.
        void release()
        {
            scheduler.init({});
            REQUIRE(settle());
        }
    };

    std::future_status poll(const Result& result)
    {
        return result.wait_for(std::chrono::seconds(0));
    }

    uint32_t references(const asset::AssetRef& ref)
    {
        return resource::AssetLifecycleManager::instance().getAssetEntry(ref.getGUID()).refCount;
    }

    resource::LoadStage lastStageOf(const asset::AssetRef& ref)
    {
        const auto records = ResourceLoadScheduler::instance().getRecentCompletions();
        const resource::CompletedLoadRecord* last = nullptr;
        for (const auto& record : records)
        {
            if (record.guid == ref.getGUID() && (!last || record.requestId > last->requestId)) last = &record;
        }
        REQUIRE((last != nullptr));
        return last->finalStage;
    }

    LoadHint hintOf(LoadImportance importance)
    {
        return LoadHint{.importance = importance};
    }
}

TEST_SUITE("ResourceLoadSharing")
{
    TEST_CASE("VK-1939: whoever polls a load that somebody else began sees it become ready")
    {
        const ImageFolder folder("VertexForge_VK1939_Poll");
        const auto wall = folder.add("wall", 4);
        SchedulerScope scope(0);

        Result first = ResourceManager::loadTextureAsync(wall);
        Result second = ResourceManager::loadTextureAsync(wall);
        CHECK(scope.scheduler.getStats().pendingCount == 1); // one load for both
        CHECK(poll(first) == std::future_status::timeout);
        CHECK(poll(second) == std::future_status::timeout); // it was "deferred", and stayed so

        scope.release();
        REQUIRE(poll(first) == std::future_status::ready);
        REQUIRE(poll(second) == std::future_status::ready);
        const Image a = first.get();
        const Image b = second.get();
        REQUIRE((a != nullptr));
        CHECK(a.get() == b.get());
        CHECK(a->width == 4);
        CHECK(references(wall) == 1);
        ResourceManager::invalidateTextureCache(wall);
    }

    TEST_CASE("VK-1939: a Critical caller pulls the load it joins forward")
    {
        const ImageFolder folder("VertexForge_VK1939_Raise");
        const auto wall = folder.add("wall", 4);

        SUBCASE("past the concurrency cap")
        {
            SchedulerScope scope(0);
            Result first = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::Low));
            Result high = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::High));
            CHECK(poll(first) == std::future_status::timeout);

            // This thread only waits from here on, as a blocking caller does.
            Result critical = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::Critical));
            REQUIRE(critical.wait_for(kDeadline) == std::future_status::ready);
            CHECK((critical.get() != nullptr));
            REQUIRE(first.wait_for(kDeadline) == std::future_status::ready);
            REQUIRE(high.wait_for(kDeadline) == std::future_status::ready);
        }
        SUBCASE("past the memory gate, which nothing else would open")
        {
            SchedulerScope scope(8);
            constexpr uint64_t foreignId = 0xFFF5'0000'1939'0001ull;
            REQUIRE(scope.cpuMemory.outstandingReservations() == 0);
            scope.cpuMemory.setBudget(resource::AssetLifecycleManager::instance().getTotalTrackedBytes() + 1000);
            scope.cpuMemory.reserveUnconditional(foreignId, 1000); // another module's

            Result first = ResourceManager::loadTextureAsync(wall);
            const auto statusBefore = poll(first);
            Result critical = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::Critical));
            const auto statusAfter = critical.wait_for(kDeadline);
            scope.cpuMemory.releaseReservation(foreignId);
            CHECK(statusBefore == std::future_status::timeout);
            REQUIRE(statusAfter == std::future_status::ready);
            CHECK((critical.get() != nullptr));
        }
    }

    TEST_CASE("VK-1942: an image whose load was dropped answers null and can be loaded again")
    {
        const ImageFolder folder("VertexForge_VK1942_Drop");
        const auto wall = folder.add("wall", 4);
        const auto floor = folder.add("floor", 8);
        SchedulerScope scope(0, 1);
        const auto token = resource::CancellationToken::create();

        SUBCASE("a full queue drops it for a more important one")
        {
            Result first = ResourceManager::loadTextureAsync(wall, {}, token);
            Result second = ResourceManager::loadTextureAsync(wall);
            Result other = ResourceManager::loadTextureAsync(floor, LoadHint{.priority = 10.0f});
            REQUIRE(poll(first) == std::future_status::ready);
            REQUIRE(poll(second) == std::future_status::ready);
            CHECK((first.get() == nullptr));
            CHECK((second.get() == nullptr));
            CHECK_FALSE(token->isCancelled()); // it belongs to the caller, who would read it as its own cancel

            scope.release();
            REQUIRE(poll(other) == std::future_status::ready);
            CHECK((other.get() != nullptr));
        }
        SUBCASE("a full queue refuses it")
        {
            Result other = ResourceManager::loadTextureAsync(floor);
            Result refused = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::Low), token);
            REQUIRE(poll(refused) == std::future_status::ready);
            CHECK((refused.get() == nullptr));
            CHECK_FALSE(token->isCancelled());
            scope.release();
            CHECK((other.get() != nullptr));
        }
        SUBCASE("cancelled by its GUID")
        {
            Result first = ResourceManager::loadTextureAsync(wall);
            CHECK(scope.scheduler.cancel(wall.getGUID()));
            REQUIRE(poll(first) == std::future_status::ready);
            CHECK((first.get() == nullptr));
        }

        scope.release();
        const Image again = ResourceManager::loadTextureAsync(wall).get();
        REQUIRE((again != nullptr));
        CHECK(again->width == 4);
        CHECK(references(wall) == 1);
        ResourceManager::invalidateTextureCache(wall);
        ResourceManager::invalidateTextureCache(floor);
    }

    TEST_CASE("VK-1900: nobody joins a load from before the file was rewritten")
    {
        const ImageFolder folder("VertexForge_VK1900_Rewrite");
        const auto wall = folder.add("wall", 4);
        SchedulerScope scope(0);

        Result before = ResourceManager::loadTextureAsync(wall);
        REQUIRE(folder.write("wall", 8));
        ResourceManager::invalidateTextureCache(wall);
        Result after = ResourceManager::loadTextureAsync(wall, hintOf(LoadImportance::Critical));
        REQUIRE(after.wait_for(kDeadline) == std::future_status::ready);
        const Image fresh = after.get();
        REQUIRE((fresh != nullptr));
        CHECK(fresh->width == 8);
        CHECK(poll(before) == std::future_status::timeout);

        // The old load ends last. Its caller still gets an image, but the cache keeps the newer one.
        scope.release();
        REQUIRE(poll(before) == std::future_status::ready);
        const Image old = before.get();
        REQUIRE((old != nullptr));
        CHECK(old.get() != fresh.get());
        CHECK(ResourceManager::loadTextureAsync(wall).get().get() == fresh.get());
        CHECK(references(wall) == 1);
        ResourceManager::invalidateTextureCache(wall);
    }

    TEST_CASE("VK-1939: a caller that cancels gives up only its own wait")
    {
        const ImageFolder folder("VertexForge_VK1939_Cancel");
        const auto wall = folder.add("wall", 4);
        SchedulerScope scope(0);
        const auto token = resource::CancellationToken::create();
        Result first = ResourceManager::loadTextureAsync(wall, {}, token);

        SUBCASE("somebody else joined before")
        {
            Result second = ResourceManager::loadTextureAsync(wall);
            token->cancel();
            scope.release();
            CHECK((second.get() != nullptr));
        }
        SUBCASE("somebody else joins afterwards")
        {
            token->cancel();
            Result second = ResourceManager::loadTextureAsync(wall);
            scope.release();
            CHECK((second.get() != nullptr));
        }
        SUBCASE("nobody else wants it: the file is not read")
        {
            token->cancel();
            scope.release();
            REQUIRE(poll(first) == std::future_status::ready);
            CHECK((first.get() == nullptr));
            CHECK(lastStageOf(wall) == resource::LoadStage::Cancelled);
            CHECK((ResourceManager::loadTextureAsync(wall).get() != nullptr));
        }
        ResourceManager::invalidateTextureCache(wall);
    }

    // Ten threads, two more than the JobSystem has slots for foreign threads, so some loads run inside submit().
    TEST_CASE("VK-1939, VK-1942: many threads load, join, cancel, drop and rewrite the same images")
    {
        constexpr uint32_t threadCount = 10;
        constexpr int operations = 1200;
        constexpr size_t imageCount = 6;

        struct Shared
        {
            std::mutex rewriting;
            uint32_t version = 1; // the width of the image in the file
        };
        const ImageFolder folder("VertexForge_VK1942_Threads");
        std::vector<asset::AssetRef> refs;
        std::vector<Shared> images(imageCount);
        for (size_t i = 0; i < imageCount; ++i)
            refs.push_back(folder.add("image" + std::to_string(i), 1));

        std::atomic<int> asked{0};
        std::atomic<int> withData{0};
        std::atomic<int> withNull{0};
        std::atomic<int> neverReady{0};
        std::atomic<int> threw{0};
        std::atomic<int> deferred{0};
        std::atomic<int> rewrites{0};
        std::atomic<int> staleAfterRewrite{0};
        {
            SchedulerScope scope(2, 4);

            const auto collect = [&](Result& result)
            {
                if (result.wait_for(kDeadline) != std::future_status::ready)
                {
                    ++neverReady;
                    return Image{};
                }
                try
                {
                    Image image = result.get();
                    ++(image ? withData : withNull);
                    return image;
                }
                catch (const std::exception&)
                {
                    ++threw;
                    return Image{};
                }
            };

            const auto work = [&, refs](uint32_t seed)
            {
                std::mt19937 random(seed);
                const auto below = [&random](uint32_t limit) { return random() % limit; };
                std::deque<Result> results;
                for (int i = 0; i < operations; ++i)
                {
                    const size_t image = below(static_cast<uint32_t>(imageCount));
                    const asset::AssetRef& ref = refs[image];
                    const uint32_t action = below(1000);
                    if (action < 700)
                    {
                        const auto token = below(3) == 0 ? resource::CancellationToken::create() : nullptr;
                        ++asked;
                        results.push_back(ResourceManager::loadTextureAsync(
                            ref, hintOf(static_cast<LoadImportance>(below(5))), token));
                        if (token && below(2) == 0) token->cancel();
                    }
                    else if (action < 760)
                        ResourceManager::invalidateTextureCache(ref);
                    else if (action < 770)
                    {
                        std::scoped_lock lock(images[image].rewriting);
                        if (folder.write("image" + std::to_string(image), images[image].version + 1))
                        {
                            const uint32_t version = ++images[image].version;
                            ++rewrites;
                            ResourceManager::invalidateTextureCache(ref);
                            ++asked;
                            Result fresh = ResourceManager::loadTextureAsync(ref, hintOf(LoadImportance::Critical));
                            const Image data = collect(fresh);
                            if (data && data->width != version) ++staleAfterRewrite;
                        }
                    }
                    else if (action < 780)
                        ResourceLoadScheduler::instance().cancel(ref.getGUID());
                    else if (action < 785)
                        ResourceLoadScheduler::instance().cancelAll();
                    else if (action < 850)
                        ResourceLoadScheduler::instance().pump();
                    else if (action < 870)
                        ResourceLoadScheduler::instance().update(glm::vec3(static_cast<float>(below(100))));
                    else if (!results.empty())
                    {
                        const auto status = poll(results.front());
                        if (status == std::future_status::deferred) ++deferred;
                        if (status == std::future_status::ready)
                        {
                            collect(results.front());
                            results.pop_front();
                        }
                    }
                    // Nobody pumps for a thread that waits here: the loads have to start each other.
                    if (results.size() > 32)
                    {
                        collect(results.front());
                        results.pop_front();
                    }
                }
                for (Result& result : results) collect(result);
            };

            std::vector<std::thread> threads;
            for (uint32_t i = 0; i < threadCount; ++i) threads.emplace_back(work, 1939u + i);
            for (std::thread& thread : threads) thread.join();
            CHECK(settle());
        }

        CAPTURE(asked.load());
        CAPTURE(withData.load());
        CAPTURE(withNull.load());
        CAPTURE(rewrites.load());
        CHECK(neverReady == 0);
        CHECK(threw == 0);
        CHECK(deferred == 0);
        CHECK(staleAfterRewrite == 0);
        CHECK(withData + withNull == asked);
        CHECK(withData > 0);

        // Nothing is left behind: every image loads, from the file as it is now, and the cache holds one reference.
        for (size_t i = 0; i < imageCount; ++i)
        {
            CAPTURE(i);
            const Image image = ResourceManager::loadTextureAsync(refs[i], hintOf(LoadImportance::Critical)).get();
            REQUIRE((image != nullptr));
            CHECK(image->width == images[i].version);
            CHECK(references(refs[i]) == 1);
            ResourceManager::invalidateTextureCache(refs[i]);
            CHECK(references(refs[i]) == 0);
        }
    }

    TEST_CASE("VK-1942: every caller gets an answer although the scheduler shuts down under them")
    {
        constexpr uint32_t threadCount = 6;
        constexpr size_t imageCount = 4;
        const ImageFolder folder("VertexForge_VK1942_Shutdown");
        std::vector<asset::AssetRef> refs;
        for (size_t i = 0; i < imageCount; ++i)
            refs.push_back(folder.add("image" + std::to_string(i), 2));

        std::atomic<int> asked{0};
        std::atomic<int> answered{0};
        std::atomic<uint32_t> running{threadCount};
        {
            SchedulerScope scope(2, 8);
            const auto work = [&, refs](uint32_t seed)
            {
                std::mt19937 random(seed);
                for (int i = 0; i < 400; ++i)
                {
                    const asset::AssetRef& ref = refs[random() % imageCount];
                    if (random() % 4 == 0) ResourceManager::invalidateTextureCache(ref);
                    const auto importance = static_cast<LoadImportance>(random() % 5);
                    ++asked;
                    Result result = ResourceManager::loadTextureAsync(ref, hintOf(importance));
                    if (result.wait_for(kDeadline) != std::future_status::ready) continue;
                    try
                    {
                        result.get();
                        ++answered;
                    }
                    catch (const std::exception&)
                    {
                        // Not answered: the check below fails.
                    }
                }
                --running;
            };
            std::vector<std::thread> threads;
            for (uint32_t i = 0; i < threadCount; ++i) threads.emplace_back(work, 1942u + i);
            for (int round = 0; running > 0; ++round)
            {
                if (round < 40)
                {
                    scope.scheduler.shutdown();
                    scope.configure(2, 8);
                }
                scope.scheduler.pump(); // what was submitted in between waits for a pump
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            for (std::thread& thread : threads) thread.join();
            CHECK(settle());
        }
        CHECK(answered == asked);
        for (const asset::AssetRef& ref : refs)
        {
            CHECK((ResourceManager::loadTextureAsync(ref, hintOf(LoadImportance::Critical)).get() != nullptr));
            ResourceManager::invalidateTextureCache(ref);
        }
    }

    TEST_CASE("VK-1939: nothing in the resource folder hands out a deferred future")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        for (const auto& entry : fs::directory_iterator(*root / "VFEngine" / "utilities" / "resource"))
        {
            if (!entry.is_regular_file()) continue;
            CAPTURE(entry.path().string());
            CHECK(repo_scan::stripComments(repo_scan::readFile(entry.path())).find("launch::deferred") ==
                  std::string::npos);
        }

        // The loader needs a Vulkan pipeline to link, so its rule is checked here: a mesh whose load was cancelled or
        // failed can be loaded again under the same path.
        const std::string loader = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine" / "graphics" / "loaders" / "AsyncMeshLoader.cpp"));
        const size_t start = loader.find("::startLoad(");
        const size_t end = loader.find("::cancelLoad(");
        REQUIRE(start != std::string::npos);
        REQUIRE(end != std::string::npos);
        const std::string startLoad = loader.substr(start, end - start);
        CHECK(startLoad.find("LoadingState::Cancelled") != std::string::npos);
        CHECK(startLoad.find("LoadingState::Error") != std::string::npos);
    }

    // Windows and a loader that need the editor or a GPU to run, so their code is read.
    TEST_CASE("VK-1939: a preview that closes or reloads does not wait for its load")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const auto body = [&root](const char* file, const char* from, const char* to)
        {
            const std::string code = repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / file));
            const size_t start = code.find(from);
            const size_t end = code.find(to);
            CAPTURE(from);
            CAPTURE(to);
            REQUIRE(start != std::string::npos);
            REQUIRE(end != std::string::npos);
            REQUIRE(start < end);
            return code.substr(start, end - start);
        };
        CHECK(body("editor/windows/preview/ImagePreviewWindow.cpp", "::releaseImage()", "::switchToImage(")
                  .find(".wait(") == std::string::npos);
        CHECK(body("editor/windows/animation/AnimationPreviewWindow.cpp", "::~AnimationPreviewWindow()", "::draw()")
                  .find(".wait(") == std::string::npos);

        // A cancelled entry that stayed would block the next load of the window, and erasing it while its thread runs
        // would block this one.
        const std::string cancel = body("graphics/loaders/AsyncTextureLoader.cpp", "::cancelLoad(", "::update()");
        const size_t kept = cancel.find("abandonedLoads.push_back(");
        REQUIRE(kept != std::string::npos);
        CHECK(cancel.find("pendingLoads.erase(it)", kept) != std::string::npos);
    }

    // The loader needs the editor's texture class and a GPU to link, so its rule is read here too.
    TEST_CASE("VK-1973: a failed texture load waits for its owner, which shows the reason and then cancels it")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const auto codeOf = [&root](const char* file)
        {
            return repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / file));
        };
        const auto body = [](const std::string& code, const char* from, const char* to)
        {
            CAPTURE(from);
            CAPTURE(to);
            const size_t start = code.find(from);
            REQUIRE(start != std::string::npos);
            const size_t end = code.find(to, start);
            REQUIRE(end != std::string::npos);
            return code.substr(start, end - start);
        };
        const auto has = [](const std::string& code, const char* text) { return code.find(text) != std::string::npos; };

        const std::string loader = codeOf("graphics/loaders/AsyncTextureLoader.cpp");
        CHECK_FALSE(has(loader, "clearFinishedLoads"));
        CHECK_FALSE(has(codeOf("core/adapters/render/EditorTextureAdapter.cpp"), "clearFinishedLoads"));
        const std::string startLoad = body(loader, "::startLoad(", "::cancelLoad(");
        CHECK(has(startLoad, "->state != services::LoadingState::Error"));
        CHECK(has(startLoad, "loadHDR(texturePath, &reason)"));
        CHECK(has(startLoad, "loadTexture(texturePath, &reason)"));
        CHECK(has(startLoad, "throw std::runtime_error(reason)"));
        const std::string upload = body(loader, "::processGPUUpload(", "::getProgress(");
        std::size_t freed = 0;
        for (size_t at = upload.find("cpuData.reset()"); at != std::string::npos; at = upload.find("cpuData.reset()", at + 1))
            ++freed;
        CHECK(freed == 3); // both failures and the success

        const std::string window = codeOf("editor/windows/preview/ImagePreviewWindow.cpp");
        const std::string draw = body(window, "::draw()", "::handleAssetDrop()");
        const size_t shown = draw.find("drawLoadError(\"Failed to load image\", loadingProgress.errorMessage)");
        REQUIRE(shown != std::string::npos);
        CHECK(shown < draw.find("drawImagePanel()"));
        CHECK(has(body(window, "::releaseImage()", "::switchToImage("),
                  "loadingProgress.isLoading() || loadingProgress.state == services::LoadingState::Error"));

        CHECK(has(body(codeOf("editor/windows/contentbrowser/AssetThumbnailCache.cpp"),
                       "progress.state == services::LoadingState::Error", "::cancelLoad("),
                  "cancelLoad(it);"));

        // The mesh preview keeps a failed upload in the same way.
        const std::string mesh = body(codeOf("graphics/controllers/preview/MeshPreviewController.cpp"),
                                      "::updateAsyncLoading()", "::getSubMeshInfo()");
        CHECK(has(mesh, "state == services::LoadingState::Cancelled"));
        CHECK_FALSE(has(mesh, "isDone()"));
        CHECK(has(codeOf("editor/windows/preview/MeshPreviewWindow.cpp"),
                  "drawLoadError(\"Failed to load mesh\", loadingProgress.errorMessage)"));
    }
}
