#include <doctest.h>

#include <asset/AssetRef.hpp>
#include <events/EventDispatcher.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/physics/PhysicsEvents.hpp>
#include <events/project/ResourceEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <impl/lifecycle/AssetLifecycleServiceImpl.hpp>
#include <config/Config.hpp>
#include <resource/AssetLifecycleManager.hpp>
#include <resource/AssetTypes.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/ResourceManager.hpp>
#include <types/ProceduralMeshWriter.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// VK-1867: a reimport rewrites a .vfMesh or .vfAnim (VK-1900: a .vfImage or .vfHdr too) under its old path and
// GUID, and nothing dropped the copies made from the old file. AssetLifecycleServiceImpl now queues what an import
// wrote and announces it from update(), the AssetLifecycle stage, when no frame task runs. The notification comes on
// the main thread since VK-1892, but the queue does not depend on it: the first test publishes from another thread.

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

    // A .vfImage or .vfHdr with one uncompressed mip. Both share the layout; the HDR one holds floats.
    bool writeImage(const std::string& path, resource::FileType type, uint32_t size)
    {
        namespace endian = resource::endian;
        const uint32_t bytes = size * size * (type == resource::FileType::HDR ? 16u : 4u);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        endian::writeLE<uint8_t>(out, static_cast<uint8_t>(type));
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
        out << std::string(bytes, '\0');
        out.close();
        return out.good();
    }

    uint32_t references(const asset::AssetRef& ref)
    {
        return resource::AssetLifecycleManager::instance().getAssetEntry(ref.getGUID()).refCount;
    }

    // Leaves an expired entry in the texture cache.
    void loadAndDrop(const asset::AssetRef& ref)
    {
        auto data = resource::ResourceManager::loadTextureAsync(ref).get();
        REQUIRE((data != nullptr));
        const std::weak_ptr<const void> watch = data;
        data.reset();
        // The worker lets go of the result a moment after it has delivered it.
        for (int i = 0; i < 5000 && !watch.expired(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(watch.expired());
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
        const std::string sky = folder.touch("sky.vfHdr");

        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        ReloadListener listener;

        std::thread importer([&]
        {
            publishImport({imported(mesh, resource::AssetType::Mesh),
                           imported(clip, resource::AssetType::Animation),
                           imported(failed, resource::AssetType::Mesh, false),
                           imported(image, resource::AssetType::Texture),
                           imported(sky, resource::AssetType::HDR),
                           imported(folder.touch("grass.vfMat"), resource::AssetType::Material),
                           imported("", resource::AssetType::Mesh)});
            publishImport({imported(mesh, resource::AssetType::Mesh)});
        });
        importer.join();
        CHECK(listener.files.empty()); // nothing on the import thread

        service.update(0.0f); // no physics handler is registered here: that must not throw
        CHECK(listener.files == std::vector<std::string>{"tank.vfMesh", "tank_run.vfAnim", "tank.vfImage", "sky.vfHdr"});
        for (const auto& thread : listener.threads)
            CHECK((thread == std::this_thread::get_id()));

        service.update(0.0f);
        CHECK(listener.files.size() == 4);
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
                       imported(folder.touch("rock_spin.vfAnim"), resource::AssetType::Animation),
                       imported(folder.touch("rock.vfImage"), resource::AssetType::Texture),
                       imported(folder.touch("sky.vfHdr"), resource::AssetType::HDR)});
        service.update(0.0f);
        dispatcher.unregisterCommandHandler<RebuildBodiesUsingMeshCommand>();

        CHECK(rebuilt == std::vector<std::string>{"rock.vfMesh"});
        CHECK(announcedBefore == 1);
        CHECK(listener.files.size() == 4);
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

    TEST_CASE("VK-1900: whoever hears of a reimported image reads the new file, although old data is still held")
    {
        const TempFolder folder("VertexForge_VK1900_Cache");
        const std::string imagePath = (folder.dir / "wall.vfImage").generic_string();
        const std::string skyPath = (folder.dir / "sky.vfHdr").generic_string();
        REQUIRE(writeImage(imagePath, resource::FileType::TEXTURE, 1));
        REQUIRE(writeImage(skyPath, resource::FileType::HDR, 1));
        const auto image = asset::AssetRef::fromPath(imagePath);
        const auto sky = asset::AssetRef::fromPath(skyPath);
        REQUIRE(image.isValid());
        REQUIRE(sky.isValid());

        const auto oldImage = resource::ResourceManager::loadTextureAsync(image).get();
        const auto oldSky = resource::ResourceManager::loadHDRAsync(sky).get();
        REQUIRE((oldImage != nullptr));
        REQUIRE((oldSky != nullptr));
        REQUIRE(oldImage->width == 1);
        REQUIRE(oldSky->width == 1);

        REQUIRE(writeImage(imagePath, resource::FileType::TEXTURE, 2));
        REQUIRE(writeImage(skyPath, resource::FileType::HDR, 2));

        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        uint32_t imageWidth = 0;
        uint32_t skyWidth = 0;
        const events::ScopedSubscription subscription(
            events::EventDispatcher::instance().subscribe<AssetReloadedNotification>(
                [&](const AssetReloadedNotification& n)
                {
                    if (n.type == resource::AssetType::Texture)
                        imageWidth = resource::ResourceManager::loadTextureAsync(image).get()->width;
                    else if (n.type == resource::AssetType::HDR)
                        skyWidth = resource::ResourceManager::loadHDRAsync(sky).get()->width;
                }));
        publishImport({imported(imagePath, resource::AssetType::Texture), imported(skyPath, resource::AssetType::HDR)});
        service.update(0.0f);

        CHECK(imageWidth == 2);
        CHECK(skyWidth == 2);
        CHECK(oldImage->width == 1);
        CHECK(oldSky->width == 1);
    }

    TEST_CASE("VK-1900: a load that began before the rewrite neither serves nor replaces a later one")
    {
        const TempFolder folder("VertexForge_VK1900_InFlight");
        const std::string path = (folder.dir / "wall.vfImage").generic_string();
        REQUIRE(writeImage(path, resource::FileType::TEXTURE, 64));
        const auto ref = asset::AssetRef::fromPath(path);
        REQUIRE(ref.isValid());

        // The first load may be waiting, running or finished when the file is declared rewritten. The result must
        // not depend on it, so the rounds only make every one of the three likely to happen.
        for (int round = 0; round < 32; ++round)
        {
            CAPTURE(round);
            auto before = resource::ResourceManager::loadTextureAsync(ref);
            resource::ResourceManager::invalidateTextureCache(ref);
            const auto after = resource::ResourceManager::loadTextureAsync(ref).get();
            const auto stale = before.get();
            REQUIRE((after != nullptr));
            REQUIRE((stale != nullptr)); // its caller still gets what it asked for
            REQUIRE((after.get() != stale.get()));

            const auto cached = resource::ResourceManager::loadTextureAsync(ref).get();
            REQUIRE((cached.get() == after.get()));
            resource::ResourceManager::invalidateTextureCache(ref);
        }
    }

    TEST_CASE("VK-1900: an invalidated cache entry gives its lifecycle reference back, and only its own")
    {
        const TempFolder folder("VertexForge_VK1900_References");
        const std::string path = (folder.dir / "wall.vfImage").generic_string();
        REQUIRE(writeImage(path, resource::FileType::TEXTURE, 1));
        const auto ref = asset::AssetRef::fromPath(path);
        REQUIRE(ref.isValid());
        REQUIRE(references(ref) == 0);

        const auto held = resource::ResourceManager::loadTextureAsync(ref).get();
        REQUIRE((held != nullptr));
        CHECK(references(ref) == 1);
        auto& lifecycle = resource::AssetLifecycleManager::instance();
        lifecycle.acquire(ref.getGUID(), resource::AssetType::Texture); // an entity that uses it
        CHECK(references(ref) == 2);

        resource::ResourceManager::invalidateTextureCache(ref);
        CHECK(references(ref) == 1);
        resource::ResourceManager::invalidateTextureCache(ref); // nothing cached any more
        CHECK(references(ref) == 1);
        lifecycle.release(ref.getGUID());
        CHECK(references(ref) == 0);
    }

    TEST_CASE("VK-1900: reading dropped data again takes no second lifecycle reference")
    {
        const TempFolder folder("VertexForge_VK1900_Expired");
        const std::string path = (folder.dir / "wall.vfImage").generic_string();
        REQUIRE(writeImage(path, resource::FileType::TEXTURE, 1));
        const auto ref = asset::AssetRef::fromPath(path);
        REQUIRE(ref.isValid());

        loadAndDrop(ref);
        REQUIRE(references(ref) == 1); // the entry waits for the periodic cleanup

        const auto again = resource::ResourceManager::loadTextureAsync(ref).get();
        REQUIRE((again != nullptr));
        CHECK(references(ref) == 1);
        resource::ResourceManager::invalidateTextureCache(ref);
        CHECK(references(ref) == 0);
    }

    TEST_CASE("VK-1900: cached data that outlives its scene cannot take a reference of the next one")
    {
        const TempFolder folder("VertexForge_VK1900_SceneClear");
        const std::string heldPath = (folder.dir / "held.vfImage").generic_string();
        const std::string droppedPath = (folder.dir / "dropped.vfImage").generic_string();
        REQUIRE(writeImage(heldPath, resource::FileType::TEXTURE, 4));
        REQUIRE(writeImage(droppedPath, resource::FileType::TEXTURE, 4));
        const auto held = asset::AssetRef::fromPath(heldPath);
        const auto dropped = asset::AssetRef::fromPath(droppedPath);
        REQUIRE(held.isValid());
        REQUIRE(dropped.isValid());

        services::AssetLifecycleServiceImpl service;
        service.registerEventHandlers();
        auto& lifecycle = resource::AssetLifecycleManager::instance();

        const auto data = resource::ResourceManager::loadTextureAsync(held).get();
        REQUIRE((data != nullptr));
        const size_t bytes = lifecycle.getAssetEntry(held.getGUID()).estimatedMemoryBytes;
        CHECK(bytes > 0);
        lifecycle.acquire(held.getGUID(), resource::AssetType::Texture); // an entity of the old scene
        loadAndDrop(dropped);

        events::EventDispatcher::instance().publish(events::scene::SceneClearedNotification{});
        CHECK(references(held) == 1); // the cache's own
        CHECK(lifecycle.getAssetEntry(held.getGUID()).estimatedMemoryBytes == bytes);
        CHECK(references(dropped) == 0);

        lifecycle.acquire(held.getGUID(), resource::AssetType::Texture); // an entity of the new scene
        resource::ResourceManager::invalidateTextureCache(held);
        CHECK(references(held) == 1);
        lifecycle.release(held.getGUID());
    }
}
