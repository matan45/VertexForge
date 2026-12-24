#include <doctest.h>

#include <asset/AssetRef.hpp>
#include <events/EventDispatcher.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/physics/PhysicsEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <resource/AssetTypes.hpp>
#include <resource/ResourceManager.hpp>
#include <types/ProceduralMeshWriter.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// VK-1867: a reimport rewrites a .vfMesh or .vfAnim under its old path and GUID, and nothing dropped the copies
// made from the old file. AssetLifecycleServiceImpl now queues what an import wrote and announces it from update(),
// the AssetLifecycle stage, when no frame task runs. The notification comes on the main thread since VK-1892, but
// the queue does not depend on it: the first test publishes from another thread.

namespace
{
    namespace fs = std::filesystem;
    using events::lifecycle::AssetReloadedNotification;
    using events::physics::RebuildBodiesUsingMeshCommand;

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

        // Exists on disk, so the asset database can register it.
        std::string touch(const char* name) const
        {
            const fs::path path = dir / name;
            std::ofstream(path, std::ios::binary) << "asset";
            return path.generic_string();
        }
    };

    struct ReloadListener
    {
        std::vector<std::string> files;
        std::vector<std::thread::id> threads;
        events::SubscriptionToken token;

        ReloadListener()
        {
            token = events::EventDispatcher::instance().subscribe<AssetReloadedNotification>(
                [this](const AssetReloadedNotification& n)
                {
                    files.push_back(fs::path(n.path).filename().string());
                    threads.push_back(std::this_thread::get_id());
                });
        }
        ~ReloadListener() { events::EventDispatcher::instance().unsubscribe(token); }
        ReloadListener(const ReloadListener&) = delete;
        ReloadListener& operator=(const ReloadListener&) = delete;
    };

    services::ImportResult imported(const std::string& path, resource::AssetType type, bool success = true)
    {
        services::ImportResult result;
        result.outputPath = path;
        result.assetType = type;
        result.success = success;
        return result;
    }

    void publishImport(std::vector<services::ImportResult> results)
    {
        events::resource::ImportCompletedNotification notification;
        notification.results = std::move(results);
        events::EventDispatcher::instance().publish(notification);
    }

    // One triangle per submesh.
    bool writeMesh(const std::string& path, uint32_t submeshCount)
    {
        std::vector<types::ProceduralSubmesh> submeshes(submeshCount);
        for (uint32_t i = 0; i < submeshCount; ++i)
        {
            submeshes[i].name = "part_" + std::to_string(i);
            for (auto& lod : submeshes[i].lods)
            {
                lod.vertices.resize(3);
                lod.vertices[1].position = glm::vec3(1.0f, 0.0f, 0.0f);
                lod.vertices[2].position = glm::vec3(0.0f, 0.0f, 1.0f);
                lod.indices = {0, 1, 2};
            }
        }
        return types::ProceduralMeshWriter::write(path, submeshes).success;
    }
}

TEST_SUITE("AssetReload")
{
    TEST_CASE("VK-1867: an import is announced once per file, from update() on the calling thread")
    {
        const TempFolder folder("VertexForge_VK1867_Queue");
        const std::string mesh = folder.touch("tank.vfMesh");
        const std::string clip = folder.touch("tank_run.vfAnim");
        const std::string failed = folder.touch("broken.vfMesh");
        const std::string image = folder.touch("tank.vfImage");

        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        ReloadListener listener;

        std::thread importer([&]
        {
            publishImport({imported(mesh, resource::AssetType::Mesh),
                           imported(clip, resource::AssetType::Animation),
                           imported(failed, resource::AssetType::Mesh, false),
                           imported(image, resource::AssetType::Texture),
                           imported("", resource::AssetType::Mesh)});
            publishImport({imported(mesh, resource::AssetType::Mesh)});
        });
        importer.join();
        CHECK(listener.files.empty()); // nothing on the import thread

        service.update(0.0f); // no physics handler is registered here: that must not throw
        CHECK(listener.files == std::vector<std::string>{"tank.vfMesh", "tank_run.vfAnim"});
        for (const auto& thread : listener.threads)
            CHECK((thread == std::this_thread::get_id()));

        service.update(0.0f);
        CHECK(listener.files.size() == 2);
    }

    TEST_CASE("VK-1867: bodies are rebuilt after the mesh was announced, and only for meshes")
    {
        const TempFolder folder("VertexForge_VK1867_Bodies");
        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        ReloadListener listener;

        auto& dispatcher = events::EventDispatcher::instance();
        std::vector<std::string> rebuilt;
        size_t announcedBefore = 0;
        dispatcher.registerCommandHandler<RebuildBodiesUsingMeshCommand>(
            [&](const RebuildBodiesUsingMeshCommand& command) -> uint32_t
            {
                rebuilt.push_back(fs::path(command.meshPath).filename().string());
                announcedBefore = listener.files.size();
                CHECK(command.submeshIndex == -1);
                return 1;
            });

        publishImport({imported(folder.touch("rock.vfMesh"), resource::AssetType::Mesh),
                       imported(folder.touch("rock_spin.vfAnim"), resource::AssetType::Animation)});
        service.update(0.0f);
        dispatcher.unregisterCommandHandler<RebuildBodiesUsingMeshCommand>();

        CHECK(rebuilt == std::vector<std::string>{"rock.vfMesh"});
        CHECK(announcedBefore == 1);
        CHECK(listener.files.size() == 2);
    }

    TEST_CASE("VK-1867: an invalidated mesh is read again although its old data is still held")
    {
        const TempFolder folder("VertexForge_VK1867_Cache");
        const std::string path = (folder.dir / "wall.vfMesh").generic_string();
        REQUIRE(writeMesh(path, 1));
        const auto ref = asset::AssetRef::fromPath(path);
        REQUIRE(ref.isValid());

        const auto old = resource::ResourceManager::loadMeshAsync(ref).get();
        REQUIRE((old != nullptr));
        CHECK(old->meshes.size() == 1);

        REQUIRE(writeMesh(path, 2));
        const auto cached = resource::ResourceManager::loadMeshAsync(ref).get();
        CHECK((cached.get() == old.get()));

        resource::ResourceManager::invalidateMeshCache(ref);
        const auto fresh = resource::ResourceManager::loadMeshAsync(ref).get();
        REQUIRE((fresh != nullptr));
        CHECK(fresh->meshes.size() == 2);
        CHECK(old->meshes.size() == 1);
    }
}
