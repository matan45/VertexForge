#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetPathMatch.hpp>
#include <resource/AssetTypes.hpp>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1898: mesh particles kept drawing the old mesh after a reimport. Their MeshGPUCache never took part in the
// VK-1867 reload, so the running effects, the cache and the VFX editor's preview all held buffers of the old file.
// The path match is tested directly. The renderers need a device, so the order that keeps them off destroyed
// buffers is pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // An empty project folder as the asset database's root. The database is a process-wide singleton.
    struct ProjectRoot
    {
        fs::path dir;

        ProjectRoot() : dir(fs::temp_directory_path() / "vf_vfx_mesh_reload")
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            REQUIRE(database().rebuildFromMetaFiles(dir.string()));
        }
        ~ProjectRoot()
        {
            database().clear();
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        ProjectRoot(const ProjectRoot&) = delete;
        ProjectRoot& operator=(const ProjectRoot&) = delete;

        static asset::AssetDatabase& database() { return asset::AssetDatabase::instance(); }
        std::string absolute(const char* relative) const { return (dir / relative).generic_string(); }
    };

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }
}

TEST_SUITE("VfxMeshReload")
{
    TEST_CASE("VK-1898: an effect's own spelling of a mesh matches the reloaded asset")
    {
        const ProjectRoot project;
        const std::string reloaded = project.absolute("assets/vfx/library/ice_shard.vfMesh");

        CHECK(asset::isSameAsset("assets/vfx/library/ice_shard.vfMesh", reloaded));
        CHECK(asset::isSameAsset("assets\\vfx\\library\\ice_shard.vfMesh", reloaded));
        CHECK(asset::isSameAsset("./assets/vfx/library/ice_shard.vfMesh", reloaded));
        CHECK(asset::isSameAsset(reloaded, "assets/vfx/library/ice_shard.vfMesh"));

        CHECK_FALSE(asset::isSameAsset("assets/vfx/library/rock_shard.vfMesh", reloaded));
        CHECK_FALSE(asset::isSameAsset("ice_shard.vfMesh", reloaded)); // the name alone is not the asset
        CHECK_FALSE(asset::isSameAsset("", reloaded));
        CHECK_FALSE(asset::isSameAsset("", ""));
    }

    TEST_CASE("VK-1898: a moved mesh is matched by its GUID under its old path")
    {
        const ProjectRoot project;
        auto& database = ProjectRoot::database();
        const std::string oldPath = project.absolute("assets/ice_shard.vfMesh");
        const std::string newPath = project.absolute("assets/vfx/ice_shard.vfMesh");
        const std::string otherPath = project.absolute("assets/rock_shard.vfMesh");

        const asset::AssetGUID guid = asset::AssetGUID::generate();
        database.registerAssetWithGUID(guid, oldPath, resource::AssetType::Mesh);
        database.registerAssetWithGUID(guid, newPath, resource::AssetType::Mesh);
        database.registerAssetWithGUID(asset::AssetGUID::generate(), otherPath, resource::AssetType::Mesh);

        CHECK(asset::isSameAsset("assets/ice_shard.vfMesh", newPath));
        CHECK_FALSE(asset::isSameAsset("assets/rock_shard.vfMesh", newPath));
    }

    TEST_CASE("VK-1900: the case of a path does not matter, as for Windows")
    {
        const ProjectRoot project;
        auto& database = ProjectRoot::database();
        const std::string oldPath = project.absolute("assets/ice_shard.vfMesh");
        const std::string newPath = project.absolute("assets/vfx/ice_shard.vfMesh");

        // By the path alone: nothing is registered.
        CHECK(asset::isSameAsset("Assets/VFX/Ice_Shard.vfmesh", newPath));
        CHECK(asset::isSameAsset(newPath, "ASSETS\\vfx\\ice_shard.vfMesh"));
        CHECK_FALSE(asset::isSameAsset("Assets/VFX/Rock_Shard.vfMesh", newPath));
        CHECK_FALSE(asset::isSameAsset("Assets/Ice_Shard.vfMesh", newPath));

        // Through the GUID of a moved file.
        const asset::AssetGUID guid = asset::AssetGUID::generate();
        database.registerAssetWithGUID(guid, oldPath, resource::AssetType::Mesh);
        database.registerAssetWithGUID(guid, newPath, resource::AssetType::Mesh);
        CHECK(asset::isSameAsset("Assets/Ice_Shard.vfMesh", newPath));
        CHECK(asset::isSameAsset(newPath, "Assets/Ice_Shard.vfMesh"));
        CHECK_FALSE(asset::isSameAsset("Assets/Ice_Shard2.vfMesh", newPath));

        // The database keeps the spelling it was given: only this lookup ignores the case.
        const std::string otherCase = project.absolute("Assets/Ice_Shard.vfMesh");
        CHECK((database.getGUIDIgnoringCase(otherCase) == guid));
        CHECK_FALSE(database.getGUID(otherCase).has_value());
        CHECK_FALSE(database.getGUIDIgnoringCase(project.absolute("Assets/Rock_Shard.vfMesh")).has_value());
        CHECK(database.getAssetCount() == 1);
    }

    TEST_CASE("VK-1898: matching registers nothing")
    {
        const ProjectRoot project;
        const auto& database = ProjectRoot::database();
        const size_t before = database.getAssetCount();

        // Two unknown paths must not match through a missing GUID either.
        CHECK_FALSE(asset::isSameAsset("assets/a.vfMesh", "assets/b.vfMesh"));

        CHECK(database.getAssetCount() == before);
        CHECK_FALSE(database.getGUID(project.absolute("assets/a.vfMesh")).has_value());
        CHECK(fs::is_empty(project.dir)); // no .vfmeta was written
    }

    TEST_CASE("VK-1898: the renderer lets go of the old buffers before the cache destroys them")
    {
        const std::string code = compactSource("graphics/controllers/VFXSceneRenderer.cpp");
        const std::string reload = bodyOf(code, "voidVFXSceneRenderer::reloadMesh(", "voidVFXSceneRenderer::reloadTexture(");

        checkInOrder(reload, {"if(!gpuMeshPipeline||!gpuMeshCache||!gpuBufferManager)", "gpuMeshCache->getLoadedMeshIds()",
                              "asset::isSameAsset(meshId,assetPath)", "gpuMeshPipeline->detachMesh(meshId);",
                              "gpuMeshCache->unloadMesh(meshId);", "asset::isSameAsset(instance.config.meshPath,assetPath)",
                              "gpuMeshPipeline->setEmitterMesh(slot,instance.config.meshPath);",
                              "gpuBufferManager->updateEmitterDrawIndexCount(slot,gpuMeshPipeline->getEmitterMeshIndexCount(slot));",
                              "staleDrawSlots.insert(slot);"});
        // It also drops the cache's transfer manager, and the next load would use it.
        CHECK(reload.find("unloadAllMeshes") == std::string::npos);

        const std::string pipeline = compactSource("graphics/render/vfx/mesh/VFXMeshGPUPipelineRender.cpp");
        CHECK(bodyOf(pipeline, "voidVFXMeshGPUPipeline::detachMesh(", "uint32_tVFXMeshGPUPipeline::")
                  .find("std::erase_if(emitterMeshes,[&meshId](constauto&entry){returnentry.second.meshId==meshId;});")
              != std::string::npos);
    }

    TEST_CASE("VK-1898: a mesh that fails to load leaves the emitter without buffers")
    {
        const std::string code = compactSource("graphics/render/vfx/mesh/VFXMeshGPUPipelineRender.cpp");
        const std::string body = bodyOf(code, "voidVFXMeshGPUPipeline::setEmitterMesh(", "voidVFXMeshGPUPipeline::setEmitterTexture(");

        // No path, failed load, no submeshes, invalid LOD 0: every early return drops the slot's old mesh.
        CHECK(countOccurrences(body, "return;") == 4);
        CHECK(countOccurrences(body, "emitterMeshes.erase(emitterIndex);return;") == 4);
    }

    TEST_CASE("VK-1898: a reloaded emitter's old draw command is cleared even while it is throttled")
    {
        // The command counts the old mesh's indices, and a throttled emitter writes no new one this frame.
        const std::string code = compactSource("graphics/controllers/VFXSceneRendererRender.cpp");
        const std::string body = bodyOf(code, "voidVFXSceneRenderer::recordComputeCommands(", "voidVFXSceneRenderer::recordGPUDrawCommands(");
        checkInOrder(body, {"for(uint32_tslot:liveDrawSlots)", "||staleDrawSlots.contains(slot))",
                            "gpuBufferManager->clearDrawCommand(cmd,slot);", "staleDrawSlots.clear();",
                            "gpuComputePipeline->dispatch("});

        // The new count goes into the config alone: a whole config would undo what the last tick wrote.
        const std::string buffers = compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerUpdate.cpp");
        const std::string update = bodyOf(buffers, "voidGPUVFXBufferManager::updateEmitterDrawIndexCount(", "voidGPUVFXBufferManager::updateEmitterState(");
        CHECK(update.find("static_cast<GPUEmitterConfig*>(configMapped)[emitterIndex].drawIndexCount=indexCount;")
              != std::string::npos);
    }

    TEST_CASE("VK-1898: the VFX preview reloads its live and its parked steps")
    {
        const std::string code = compactSource("graphics/controllers/preview/VFXPreviewController.cpp");
        const std::string body = bodyOf(code, "voidVFXPreviewController::reloadMesh(", "voidVFXPreviewController::setParams(");
        checkInOrder(body, {"addUser(meshPipeline.get());", ":bundles)", "addUser(bundle.mesh.get());", ":parkedBundles)",
                            "addUser(bundle.mesh.get());", "mesh->setMesh(\"\");", "previewMeshCache->unloadMesh(meshId);",
                            "mesh->setMesh(path);"});
    }

    TEST_CASE("VK-1898: both VFX adapters listen for reloaded meshes until their renderers go")
    {
        const std::string runtime = compactSource("core/adapters/vfx/VFXRuntimeAdapter.cpp");
        CHECK(runtime.find("dispatcher.subscribe<events::lifecycle::AssetReloadedNotification>("
                           "[this](constevents::lifecycle::AssetReloadedNotification&n){"
                           "if(!renderer)return;if(n.type==resource::AssetType::Mesh)renderer->reloadMesh(n.path);"
                           "elseif(n.type==resource::AssetType::Texture)renderer->reloadTexture(n.path);}));")
              != std::string::npos);
        checkInOrder(bodyOf(runtime, "VFXRuntimeAdapter::~VFXRuntimeAdapter()", "voidVFXRuntimeAdapter::init("),
                     {"unsubscribeTerrainNotifications();", "renderer.reset();"});

        const std::string preview = compactSource("core/adapters/vfx/VFXPreviewAdapter.cpp");
        checkInOrder(bodyOf(preview, "VFXPreviewAdapter::VFXPreviewAdapter()", "VFXPreviewAdapter::~VFXPreviewAdapter()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(", "controller->reloadMesh(notification.path);"});
        checkInOrder(bodyOf(preview, "VFXPreviewAdapter::~VFXPreviewAdapter()", "VFXPreviewAdapter::getController("),
                     {"unsubscribe(assetReloadToken);", "controllers.clear();"});
    }
}
