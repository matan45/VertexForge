#include <doctest.h>

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <core/TextureFormat.hpp>
#include <events/EventDispatcher.hpp>
#include <events/project/ResourceEvents.hpp>
#include <render/decal/DecalTextureKey.hpp>
#include <render/gpudriven/scene/TextureMipCheck.hpp>
#include <config/Config.hpp>
#include <render/ibl/HdrSourceEpoch.hpp>
#include <print/Log.hpp>
#include <resource/AssetTypes.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/TextureMipLayout.hpp>
#include <resource/TextureResource.hpp>
#include <resource/TextureStreamHandle.hpp>
#include <windows/asset/GeneratedTextureAsset.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last
#include <psapi.h>

// VK-1900: a reimported texture or HDR stayed on screen as the old picture, because every cache that had uploaded it
// kept its own copy. AssetReloadedNotification now comes for them too, and each owner replaces its copy in place, so
// the bindless slot or descriptor set that materials, decals and widgets hold stays valid. What needs no device is
// tested directly; the order inside the owners, which keeps the GPU off destroyed images, is pinned as source text.
// The queue and the CPU caches are covered by test_asset_reload.

namespace
{
    namespace fs = std::filesystem;
    using resource::TextureCompressionFormat;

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

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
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

    bool contains(const std::string& code, const char* text) { return code.find(text) != std::string::npos; }
}

TEST_SUITE("TextureReload")
{
    TEST_CASE("VK-1900: the file decides the compression, the consumer decides sRGB or linear")
    {
        constexpr auto SRGB = vk::Format::eR8G8B8A8Srgb;
        constexpr auto LINEAR = vk::Format::eR8G8B8A8Unorm;

        CHECK((core::resolveTextureFormat(TextureCompressionFormat::Uncompressed, SRGB) == SRGB));
        CHECK((core::resolveTextureFormat(TextureCompressionFormat::Uncompressed, LINEAR) == LINEAR));
        CHECK((core::resolveTextureFormat(TextureCompressionFormat::BC7, SRGB) == vk::Format::eBc7SrgbBlock));
        CHECK((core::resolveTextureFormat(TextureCompressionFormat::BC7, LINEAR) == vk::Format::eBc7UnormBlock));
        CHECK((core::resolveTextureFormat(TextureCompressionFormat::BC6H, vk::Format::eR32G32B32A32Sfloat)
               == vk::Format::eBc6HUfloatBlock));

        // A copy remembers what it was asked for, not what it got: an uncompressed file reimported as BC7, or the
        // other way round, keeps its colour space.
        const std::string load = compactSource("graphics/core/TextureLoad.cpp");
        const size_t first = load.find("requestedFormat=");
        REQUIRE(first != std::string::npos);
        CHECK(load.find("requestedFormat=", first + 1) != std::string::npos); // from a file and from data
    }

    TEST_CASE("VK-1900: a mip read from a rewritten file is refused unless it has the expected size")
    {
        resource::TextureStreamHeader header;
        header.mipInfos.resize(2);
        header.mipInfos[0].width = 4;
        header.mipInfos[0].height = 2;
        header.mipInfos[0].dataSize = 32;
        header.mipInfos[1].width = 2;
        header.mipInfos[1].height = 1;
        header.mipInfos[1].dataSize = 8;

        resource::MipLevelData mip;
        mip.width = 4;
        mip.height = 2;
        mip.dataSize = 32;
        mip.data.resize(32);
        CHECK(render::gpudriven::isMipOfHeader(header, 0, mip));
        CHECK_FALSE(render::gpudriven::isMipOfHeader(header, 1, mip));
        CHECK_FALSE(render::gpudriven::isMipOfHeader(header, 2, mip)); // no such level

        SUBCASE("other width") { mip.width = 8; }
        SUBCASE("other height") { mip.height = 1; }
        SUBCASE("other size") { mip.dataSize = 16; }
        SUBCASE("less data than it claims") { mip.data.resize(31); }
        SUBCASE("nothing read") { mip = {}; }
        CHECK_FALSE(render::gpudriven::isMipOfHeader(header, 0, mip));
    }

    TEST_CASE("VK-1900: the numbers of a rewritten file do not decide how much of it is read")
    {
        // One BC7 texture of 8x8 with all its mips: 64, 16, 16 and 16 bytes.
        struct Mip
        {
            uint32_t size = 0;
            uint32_t bytes = 0;
            uint32_t claimedBytes = 0;
        };
        TempFolder temp("vf_texture_stream_rewritten");
        const std::string path = (temp.dir / "rock.vfImage").string();
        const auto writeImage = [&path](TextureCompressionFormat compression, const std::vector<Mip>& mips)
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            const auto write32 = [&file](uint32_t value) { file.write(reinterpret_cast<const char*>(&value), 4); };
            const auto write8 = [&file](uint8_t value) { file.put(static_cast<char>(value)); };
            write8(static_cast<uint8_t>(resource::FileType::TEXTURE));
            for (const uint32_t part : {AssetFormatVersion::major, AssetFormatVersion::minor, AssetFormatVersion::patch})
                write32(part);
            for (const uint32_t part : {mips[0].size, mips[0].size, 4u, static_cast<uint32_t>(mips.size())}) write32(part);
            write8(static_cast<uint8_t>(compression));
            for (const Mip& mip : mips)
            {
                write32(mip.size);
                write32(mip.size);
                write32(mip.claimedBytes);
                for (uint32_t i = 0; i < mip.bytes; ++i) write8(static_cast<uint8_t>(i));
            }
        };

        writeImage(TextureCompressionFormat::BC7, {{8, 64, 64}, {4, 16, 16}, {2, 16, 16}, {1, 16, 16}});
        const auto stream = resource::TextureStreamResource::openStream(path);
        REQUIRE(stream != nullptr);
        std::vector<resource::MipLevelData> mips;
        REQUIRE(stream->readMipRange(1, 3, mips));
        REQUIRE(mips.size() == 3);
        CHECK(mips[0].width == 4);
        CHECK(mips[2].width == 1);
        CHECK(mips[2].data.size() == 16);
        CHECK(mips[2].data[15] == 15);

        resource::MipLevelData mip;
        SUBCASE("a broken size")
        {
            writeImage(TextureCompressionFormat::BC7, {{8, 64, 0xFFFFFFF0u}, {4, 16, 16}, {2, 16, 16}, {1, 16, 16}});
            CHECK_FALSE(stream->readMipLevel(0, mip));
            CHECK(mip.data.empty());
            CHECK_FALSE(stream->readMipRange(0, 3, mips));
        }
        SUBCASE("other dimensions")
        {
            writeImage(TextureCompressionFormat::BC7, {{16, 256, 256}, {8, 64, 64}, {4, 16, 16}});
            CHECK_FALSE(stream->readMipLevel(0, mip));
            CHECK(mip.data.empty());
        }
        SUBCASE("a shorter file")
        {
            writeImage(TextureCompressionFormat::BC7, {{8, 64, 64}});
            CHECK(stream->readMipLevel(0, mip));
            CHECK_FALSE(stream->readMipLevel(1, mip));
        }
        SUBCASE("an uncompressed file is stored as BGRA")
        {
            writeImage(TextureCompressionFormat::Uncompressed, {{1, 4, 4}});
            const auto pixels = resource::TextureStreamResource::openStream(path);
            REQUIRE(pixels != nullptr);
            REQUIRE(pixels->readMipLevel(0, mip));
            CHECK((mip.data == std::vector<uint8_t>{2, 1, 0, 3}));
        }
    }

    TEST_CASE("VK-1900: a decal set is found by any of its three textures")
    {
        const std::string key = render::decal::makeDecalTextureKey("D:/g/a.vfImage", "D:/g/n.vfImage", "D:/g/o.vfImage");
        CHECK(render::decal::decalKeyUsesTexture(key, "D:/g/a.vfImage"));
        CHECK(render::decal::decalKeyUsesTexture(key, "D:/g/n.vfImage"));
        CHECK(render::decal::decalKeyUsesTexture(key, "D:\\g\\o.vfImage"));
        CHECK_FALSE(render::decal::decalKeyUsesTexture(key, "D:/g/x.vfImage"));
        CHECK_FALSE(render::decal::decalKeyUsesTexture(key, "a.vfImage"));
        CHECK_FALSE(render::decal::decalKeyUsesTexture(key, ""));

        // An empty part is the fallback texture, which no file can change.
        const std::string albedoOnly = render::decal::makeDecalTextureKey("D:/g/a.vfImage", "", "");
        CHECK(render::decal::decalKeyUsesTexture(albedoOnly, "D:/g/a.vfImage"));
        CHECK_FALSE(render::decal::decalKeyUsesTexture(albedoOnly, ""));
        CHECK(albedoOnly != render::decal::makeDecalTextureKey("", "D:/g/a.vfImage", ""));
    }

    TEST_CASE("VK-1900: a reimported HDR is a new source for the environment bake, a repeated request is not")
    {
        const uint64_t sky = render::ibl::sourceEpochFor("D:/g/sky.vfHdr", 0);
        CHECK(render::ibl::sourceEpochFor("D:/g/sky.vfHdr", 0) == sky);
        CHECK(render::ibl::sourceEpochFor("D:/g/sky.vfHdr", 1) != sky);
        CHECK(render::ibl::sourceEpochFor("D:/g/sky.vfHdr", 256) != render::ibl::sourceEpochFor("D:/g/sky.vfHdr", 1));
        CHECK(render::ibl::sourceEpochFor("D:/g/dusk.vfHdr", 0) != sky);

        const std::string capture = compactSource("graphics/render/ibl/HdrEnvironmentCapture.cpp");
        checkInOrder(bodyOf(capture, "boolHdrEnvironmentCapture::reloadSource(", "voidHdrEnvironmentCapture::pollSource("),
                     {"if(!asset::isSameAsset(sourcePath,path))returnfalse;", "++sourceGeneration;",
                      "pendingEpoch=sourceEpochFor(sourcePath,sourceGeneration);", "loadHDRAsync("});
        // Going back to the resident source drops the other one that was still being decoded.
        checkInOrder(bodyOf(capture, "voidHdrEnvironmentCapture::setSource(", "boolHdrEnvironmentCapture::reloadSource("),
                     {"if(hasSrc&&epoch==sourceEpoch){", "pendingFuture={};", "return;", "loadHDRAsync("});
    }

    TEST_CASE("VK-1900: every owner points its slot or set at the new image before the old one goes")
    {
        struct Owner
        {
            const char* file;
            const char* type;
            const char* repoint;
            const char* drop;
        };
        for (const Owner& owner : {
                 Owner{"graphics/render/ui/UIRenderPipelineRecord.cpp", "UIRenderPipeline",
                       "uiBindless.updateTexture(entry.bindlessIndex,", "entry.texture=std::move(fresh);"},
                 Owner{"graphics/render/billboard/BillboardPipeline.cpp", "BillboardPipeline",
                       "updateDescriptorSet(entry.descriptorSet,", "entry.texture=std::move(fresh);"},
                 Owner{"graphics/render/tools/UICanvasImageRenderer.cpp", "UICanvasImageRenderer",
                       "updateDescriptorSet(entry.descriptorSet,", "entry.texture=std::move(fresh);"},
                 Owner{"graphics/render/vfx/bindless/VFXBindlessTextures.cpp", "VFXBindlessTextures",
                       "manager_->updateTexture(*slot,", "texture=std::move(fresh);"},
                 Owner{"graphics/render/vfx/scene/VFXScenePipeline.cpp", "VFXScenePipeline",
                       "constautoold=std::exchange(customTexture,std::move(fresh));", "updateDescriptorSet();"},
                 Owner{"graphics/render/vfx/billboard/VFXBillboardPipelineRender.cpp", "VFXBillboardPipeline",
                       "constautoold=std::exchange(customTexture,std::move(fresh));", "updateDescriptorSets();"},
                 Owner{"graphics/render/vfx/ribbon/VFXRibbonPreviewPipelineRender.cpp", "VFXRibbonPreviewPipeline",
                       "constautoold=std::exchange(customTexture,std::move(fresh));", "updateDescriptorSets();"},
                 Owner{"graphics/render/decal/DecalPipelineRender.cpp", "DecalPipeline",
                       "replaced.push_back(std::exchange(texture,std::move(fresh)));", "freeDescriptorSets("},
                 Owner{"graphics/render/material/MaterialTextureCache.cpp", "MaterialTextureCache",
                       "replaced.push_back(std::exchange(cached.texture,std::move(fresh)));", "freeMaterialDescriptorSets();"},
             })
        {
            CAPTURE(owner.file);
            const std::string type = owner.type;
            const std::string code = compactSource(owner.file);
            CHECK(contains(code, ("bool" + type + "::usesTexture(conststd::string&path)").c_str()));
            const std::string reload = bodyOf(code, "bool" + type + "::reloadTexture(core::TextureReloadSource&source){",
                                              type + "::");
            // The colour space is the old copy's, and a file that cannot be read changes nothing.
            checkInOrder(reload, {"source.matches(", "source.create(", "->getRequestedFormat())", owner.repoint, owner.drop});
        }
    }

    TEST_CASE("VK-1900: the streamer swaps the image behind a slot that never changes")
    {
        const std::string code = compactSource("graphics/render/gpudriven/scene/TextureStreamManager.cpp");
        // A file that cannot be read keeps the old image, and nobody reads it with the old offsets any more.
        checkInOrder(bodyOf(code, "boolTextureStreamManager::reloadTexture(", "boolTextureStreamManager::"),
                     {"loadTexture(", "current.handle.reset();", "retries.failed(", "returnfalse;",
                      "fresh.bindlessIndex=current.bindlessIndex;", "fresh.tailOnly=current.tailOnly;",
                      "fresh.pinned=current.pinned;",
                      "bindlessTextures.updateTexture(fresh.bindlessIndex,fresh.gpu.view,sampler);",
                      "retireImage(current.gpu);", "current=std::move(fresh);", "retries.forget(key);"});

        // The two places that read mips check them against the header they were asked for.
        CHECK(contains(compactSource("graphics/render/gpudriven/scene/TextureStreamManagerUpdate.cpp"), "isMipOfHeader("));
        CHECK(contains(compactSource("graphics/render/virtualtexture/svt/SVTManager.cpp"), "isMipOfHeader("));
    }

    TEST_CASE("VK-1900: the scene waits for the device once, and only when something shows the texture")
    {
        const std::string scene = compactSource("graphics/controllers/OffScreenController.cpp");
        checkInOrder(bodyOf(scene, "voidOffScreenController::textureReload(", "voidOffScreenController::hdrReload("),
                     {"if(!handler||!handler->usesTexture(texturePath))return;", "waitForIdle();",
                      "core::TextureReloadSourcesource(device,texturePath);", "handler->reloadTexture(source);"});
        // The environment keeps its old maps until the new bake is ready.
        CHECK_FALSE(contains(bodyOf(scene, "voidOffScreenController::hdrReload(", "OffScreenController::"), "waitForIdle"));

        const std::string passes = compactSource("graphics/render/RenderPassHandlerConfig.cpp");
        const std::string uses = bodyOf(passes, "boolRenderPassHandler::usesTexture(", "voidRenderPassHandler::reloadTexture(");
        const std::string reload = bodyOf(passes, "voidRenderPassHandler::reloadTexture(",
                                          "voidRenderPassHandler::reloadHdrEnvironment(");
        for (const std::string owner : {"decalPipeline", "billboardPipeline", "uiPipeline", "debugRenderer"})
        {
            CAPTURE(owner);
            CHECK(contains(uses, ("shows(" + owner + ")").c_str()));
            CHECK(contains(reload, ("if(" + owner + ")" + owner + "->reloadTexture(source);").c_str()));
        }
        CHECK(contains(uses, "gpuDrivenRenderer->usesTextureAsset(path)"));
        // One cache for both: replacing it twice would leave the bindless slots on images that are gone.
        checkInOrder(reload, {"gpuDrivenRenderer->reloadTextureAsset(source);",
                              "elseif(meshPipelineInitialized)meshPipeline->getMaterialTextureCache().reloadTexture(source);"});

        const std::string adapter = compactSource("core/adapters/render/OffScreenAdapter.cpp");
        checkInOrder(adapter, {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                               "caseresource::AssetType::Mesh:this->offScreen->meshReload(notification.path);",
                               "caseresource::AssetType::Texture:this->offScreen->textureReload(notification.path);",
                               "caseresource::AssetType::HDR:this->offScreen->hdrReload(notification.path);"});
    }

    TEST_CASE("VK-1900: materials keep their bindless slot, and SVT pages the new file")
    {
        const std::string code = compactSource("graphics/render/gpudriven/GPUDrivenRendererScene.cpp");
        const std::string reload = bodyOf(code, "voidGPUDrivenRenderer::reloadTextureAsset(",
                                          "voidGPUDrivenRenderer::renewSVTRegistration(");
        // The keys are collected before anything is replaced, and a slot of the streamer is left to it.
        checkInOrder(reload, {"constcore::TextureFileMatchfile(source.getPath());",
                              "streamed=textureStreamManager->keysOf(file);",
                              "cached=materials.textureCache->keysOf(file);",
                              "if(materials.textureCache->reloadTexture(source))invalidateTerrainLayerData();",
                              "textureStreamManager->isRegistered(key)))continue;",
                              "bindlessTextures->updateTexture(bindlessTextures->getTextureIndex(key.text()),",
                              "textureStreamManager->forgetFailed(source.getPath());",
                              "if(textureStreamManager->isPinned(key))invalidateTerrainLayerData();",
                              "textureStreamManager->reloadTexture(key);", "renewSVTRegistration(key);",
                              "materials.registeredMaterials.erase(materialPath);", "shadowSystem->notifySceneChanged();"});

        // The old tag goes before SVT is asked again, and what SVT refuses streams as a whole image.
        checkInOrder(bodyOf(code, "voidGPUDrivenRenderer::renewSVTRegistration(", "GPUDrivenRenderer::"),
                     {"svtTaggedIndices.erase(key)==0)return;", "svtManager->unregisterTexture(key.path(),key.srgb());",
                      "registerMaterialTexture(key);"});
        checkInOrder(bodyOf(code, "boolGPUDrivenRenderer::registerMaterialTexture(", "GPUDrivenRenderer::"),
                     {"resolveTextureSlot(key,mayPage?TextureResidency::TailOnly:TextureResidency::Full);",
                      "if(slot==INVALID_TEXTURE_INDEX)returnfalse;", "svtManager->registerTexture(key.path(),key.srgb());",
                      "svtTaggedIndices[key]=tagged;", "svtManager->setFallbackIndex(", "tagged==INVALID_TEXTURE_INDEX||",
                      "textureStreamManager->registerTexture(key,TextureResidency::Full);"});
    }

    TEST_CASE("VK-1900: a material texture that could not be loaded is asked for again after a reimport")
    {
        const std::string code = compactSource("graphics/render/material/MaterialTextureCache.cpp");
        const size_t load = code.find("boolMaterialTextureCache::loadTexture(");
        REQUIRE(load != std::string::npos);
        checkInOrder(code.substr(load), {"failedTextures.failed(key,now);returnfalse;", "failedTextures.failed(key,now);returnfalse;",
                            "failedTextures.forget(key);"});
        CHECK(contains(bodyOf(code, "boolMaterialTextureCache::usesTexture(", "MaterialTextureCache::"), "failedTextures.any("));
        checkInOrder(bodyOf(code, "boolMaterialTextureCache::reloadTexture(", "MaterialTextureCache::"),
                     {"failedTextures.forgetIf(", "if(replaced.empty()&&retried==0)returnfalse;"});
    }

    TEST_CASE("VK-1900: every preview takes the new texture")
    {
        struct Listener
        {
            const char* file;
            const char* forward;
        };
        for (const Listener& listener : {
                 Listener{"core/adapters/render/MaterialPreviewAdapter.cpp", "controller->reloadTexture(notification.path);"},
                 Listener{"core/adapters/render/UILayerPreviewAdapter.cpp", "controller->reloadTexture(notification.path);"},
                 Listener{"core/adapters/render/ThumbnailRenderAdapter.cpp",
                          "materialController->reloadTexture(notification.path);"},
                 Listener{"core/adapters/vfx/VFXPreviewAdapter.cpp", "controller->reloadTexture(notification.path);"},
                 Listener{"editor/windows/contentbrowser/ContentBrowser.cpp", "thumbnailCache.invalidateRendered();"},
             })
        {
            CAPTURE(listener.file);
            const std::string code = compactSource(listener.file);
            checkInOrder(code, {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                                "resource::AssetType::Texture", listener.forward});
            CHECK(contains(code, "unsubscribe(assetReloadToken);"));
        }

        // The rig preview rebuilds, which reads every file again.
        checkInOrder(bodyOf(compactSource("graphics/controllers/preview/PrefabRigPreviewController.cpp"),
                            "voidPrefabRigPreviewController::onAssetReloaded(", "PrefabRigPreviewController::"),
                     {"type==resource::AssetType::Texture&&", "pipelines[i]->usesTexture(path)", "reloadRequested=true;"});

        // A seek brings a parked step back as it is.
        checkInOrder(bodyOf(compactSource("graphics/controllers/preview/VFXPreviewController.cpp"),
                            "voidVFXPreviewController::reloadTexture(", "VFXPreviewController::"),
                     {"visitAll(pipeline,meshPipeline,ribbonPipeline);",
                      ":bundles)visitAll(bundle.billboard,bundle.mesh,bundle.ribbon);",
                      ":parkedBundles)visitAll(bundle.billboard,bundle.mesh,bundle.ribbon);",
                      "target.usesTexture(assetPath)", "if(!used)return;", "waitIdle();",
                      "core::TextureReloadSourcesource(device,assetPath);", "target.reloadTexture(source);"});

        checkInOrder(bodyOf(compactSource("graphics/controllers/preview/UILayerPreviewController.cpp"),
                            "voidUILayerPreviewController::reloadTexture(", "UILayerPreviewController::"),
                     {"uiPipeline->usesTexture(texturePath)", "return;", "waitIdle();", "uiPipeline->reloadTexture(source);"});
    }

    TEST_CASE("VK-1900: the mesh particle preview replaces its material's maps with their own formats")
    {
        const std::string code = compactSource("graphics/render/vfx/mesh/VFXMeshPreviewPipelineRender.cpp");
        const std::string reload = bodyOf(code, "boolVFXMeshPreviewPipeline::reloadTexture(", "VFXMeshPreviewPipeline::");
        checkInOrder(reload, {"replaced.push_back(std::exchange(texture,std::move(fresh)));",
                              "source.matches(currentTexturePath)", "customTexture->getRequestedFormat()",
                              "{&matAlbedoTexture,&matNormalTexture,&matOrmTexture,&matEmissiveTexture};",
                              "{vk::Format::eR8G8B8A8Srgb,vk::Format::eR8G8B8A8Unorm,vk::Format::eR8G8B8A8Unorm,"
                              "vk::Format::eR8G8B8A8Srgb};",
                              "source.matches(materialMapPaths[i])", "pushConstants.materialFlags=loadedMaterialFlags();",
                              "updateDescriptorSets();"});
        CHECK(contains(code, "paths{resolved.albedoPath,resolved.normalPath,ormPath,resolved.emissivePath};"));
    }

    TEST_CASE("VK-1936: an effect preview remembers a texture that could not be loaded, so a reimport repairs it")
    {
        struct Pipeline
        {
            const char* file;
            const char* type;
        };
        for (const Pipeline& pipeline : {
                 Pipeline{"graphics/render/vfx/billboard/VFXBillboardPipelineRender.cpp", "VFXBillboardPipeline"},
                 Pipeline{"graphics/render/vfx/mesh/VFXMeshPreviewPipelineRender.cpp", "VFXMeshPreviewPipeline"},
                 Pipeline{"graphics/render/vfx/ribbon/VFXRibbonPreviewPipelineRender.cpp", "VFXRibbonPreviewPipeline"},
             })
        {
            CAPTURE(pipeline.file);
            const std::string type = pipeline.type;
            const std::string code = compactSource(pipeline.file);

            const std::string set = bodyOf(code, "void" + type + "::setTexture(", type + "::");
            checkInOrder(set, {"if(texturePath==currentTexturePath&&(customTexture||texturePath.empty())){return;}",
                               "waitIdle();", "customTexture.reset();", "currentTexturePath=texturePath;",
                               "loadTextureFromFile("});
            CHECK_FALSE(contains(set, "currentTexturePath.clear("));

            const std::string uses = bodyOf(code, "bool" + type + "::usesTexture(", type + "::");
            CHECK(contains(uses, "asset::isSameAsset(currentTexturePath,path)"));
            CHECK_FALSE(contains(uses, "customTexture"));

            const std::string reload = bodyOf(code, "bool" + type + "::reloadTexture(", type + "::");
            CHECK(contains(reload, "source.matches(currentTexturePath)"));
            CHECK_FALSE(contains(reload, "customTexture&&source.matches("));
            CHECK_FALSE(contains(reload, "!customTexture||"));
            CHECK(contains(reload, "vk::Format::eR8G8B8A8Srgb"));
        }
    }

    TEST_CASE("VK-1900: the material preview reads values as values, and drops an old texture only on an idle GPU")
    {
        const std::string code = compactSource("graphics/controllers/preview/MaterialPreviewController.cpp");
        checkInOrder(code, {"material::TextureSlot::Albedo", "material::TextureSlot::Emission",
                            "core::resolveTextureFormat(", "srgb?vk::Format::eR8G8B8A8Srgb:vk::Format::eR8G8B8A8Unorm"});
        checkInOrder(bodyOf(code, "voidMaterialPreviewController::reloadTexture(", "voidMaterialPreviewController::"),
                     {"if(!inMaterial&&!inPreview)return;", "waitIdle();",
                      "meshPipeline->getMaterialTextureCache().reloadTexture(source);",
                      "loadTextureFromFileImpl(device,key.first,key.second);", "if(!fresh.valid)continue;",
                      "destroyTextureImpl(device,texture);", "texture=std::move(fresh);", "requestDescriptorUpdate();"});
        // The set of every image is written before that image is drawn again.
        CHECK(contains(bodyOf(code, "voidMaterialPreviewController::requestDescriptorUpdate(", "MaterialPreviewController::"),
                       "pendingDescriptorUpdateFrames.assign(imageCount,true);"));
    }

    TEST_CASE("VK-1900: only caches that take a lifecycle reference give one back")
    {
        const std::string unload = bodyOf(compactSource("utilities/resource/ResourceManager.cpp"),
                                          "voidResourceManager::unloadUnusedResources(", "ResourceManager::");
        CHECK(contains(unload, "releaseExpired(animationCache);"));
        CHECK_FALSE(contains(unload, "releaseExpired(animatorCache);")); // loadAnimator takes none
        CHECK(contains(unload, "cleanExpired(animatorCache);"));
    }

    TEST_CASE("VK-1900: the scene's effects wait for the device once, and only when they show the texture")
    {
        const std::string code = compactSource("graphics/controllers/VFXSceneRenderer.cpp");
        checkInOrder(bodyOf(code, "voidVFXSceneRenderer::reloadTexture(", "uint32_tVFXSceneRenderer::pickInstanceSeed("),
                     {"bindlessTextures->usesTexture(assetPath)", "cpuPipeline->usesTexture(assetPath)",
                      "if(!inTable&&!inCpuPipeline){return;}", "waitIdle();",
                      "core::TextureReloadSourcesource(device,assetPath);", "bindlessTextures->reloadTexture(source);",
                      "cpuPipeline->reloadTexture(source);"});
    }

    TEST_CASE("VK-1900: an emitter whose texture could not be loaded asks for it again after a reimport")
    {
        const std::string table = compactSource("graphics/render/vfx/bindless/VFXBindlessTextures.cpp");
        CHECK(contains(bodyOf(table, "boolVFXBindlessTextures::usesTexture(", "boolVFXBindlessTextures::reloadTexture("),
                       "returntable_.anyFailed(names)||"));

        const std::string code = compactSource("graphics/controllers/VFXSceneRenderer.cpp");
        checkInOrder(bodyOf(code, "voidVFXSceneRenderer::reloadTexture(", "voidVFXSceneRenderer::retryEmitterTextures("),
                     {"waitIdle();", "if(bindlessTextures->forgetFailed(source)){retryEmitterTextures();}"});
        // Every texture that createInstance sets; a dormant instance has no emitter slot.
        checkInOrder(bodyOf(code, "voidVFXSceneRenderer::retryEmitterTextures(", "uint32_tVFXSceneRenderer::pickInstanceSeed("),
                     {"if(!instance.gpuDriven){continue;}", "gpuRenderPipeline->setEmitterTexture(slot,config.texturePath);",
                      "gpuMeshPipeline->setEmitterTexture(slot,config.texturePath);",
                      "applyMeshMaterial(slot,config.materialPath);",
                      "gpuRibbonPipeline->setEmitterTexture(slot,config.texturePath);",
                      "gpuDistortionPipeline->setEmitterDistortionTexture(slot,config.distortionTexturePath);"});

        // The CPU fallback has one texture for all its emitters.
        const std::string cpu = compactSource("graphics/render/vfx/scene/VFXScenePipeline.cpp");
        checkInOrder(bodyOf(cpu, "voidVFXScenePipeline::setTexture(", "boolVFXScenePipeline::usesTexture("),
                     {"if(texturePath==currentTexturePath){failedTexturePath.clear();return;}", "failedTexturePath=texturePath;",
                      "currentTexturePath=texturePath;failedTexturePath.clear();"});
        checkInOrder(cpu.substr(cpu.find("boolVFXScenePipeline::usesTexture(")),
                     {"isSameAsset(customTexture?currentTexturePath:failedTexturePath,path);",
                      "source.matches(customTexture?currentTexturePath:failedTexturePath)",
                      "currentTexturePath=std::exchange(failedTexturePath,{});", "updateDescriptorSet();"});
    }

    TEST_CASE("VK-1900: a texture whose file could not be read is opened again when its retry is due")
    {
        const std::string code = compactSource("graphics/render/gpudriven/scene/TextureStreamManagerUpdate.cpp");
        checkInOrder(bodyOf(code, "boolTextureStreamManager::reopenFiles(", "TextureStreamManager::planMips("),
                     {"if(!texture.handle&&!retries.blocked(key,now))due.push_back(key);",
                      "if(reloadTexture(key)&&isPinned(key))pinnedChanged=true;"});
        // Before the plan, so that the mips of the new file are planned at once.
        checkInOrder(bodyOf(code, "boolTextureStreamManager::update(", "TextureStreamManager::collectReads("),
                     {"collectReads(now);", "reopenFiles(now);", "planMips();", "applyPlan(now);", "startReads(now);"});
    }

    TEST_CASE("VK-1900: nobody empties the pixels other loaders still read")
    {
        // ResourceManager hands one TextureData to every loader of a file.
        for (const char* file : {"graphics/core/TextureLoad.cpp", "graphics/core/Texture.cpp",
                                 "graphics/core/TextureReloadSource.cpp"})
        {
            CAPTURE(file);
            CHECK_FALSE(contains(compactSource(file), "releaseCPUData("));
        }
        // The image preview decompresses a copy.
        const std::string preview = compactSource("editor/windows/preview/ImagePreviewWindow.cpp");
        CHECK(contains(preview, "decompressAllMips(source)"));
        CHECK_FALSE(contains(preview, "decompressAllMips(*textureData)"));
    }

    TEST_CASE("VK-1900: an unloaded material texture leaves no descriptor set behind")
    {
        const std::string code = compactSource("graphics/render/material/MaterialTextureCache.cpp");
        checkInOrder(bodyOf(code, "voidMaterialTextureCache::unloadTexture(", "MaterialTextureCache::usesTexture("),
                     {"textureCache.erase(it);", "freeMaterialDescriptorSets();"});
    }

    TEST_CASE("VK-1900: the image preview shows the new file and keeps the user's view of it")
    {
        const std::string code = compactSource("editor/windows/preview/ImagePreviewWindow.cpp");
        const std::string constructor = bodyOf(code, "ImagePreviewWindow::ImagePreviewWindow(",
                                               "voidImagePreviewWindow::updateWindowTitle(");
        checkInOrder(constructor, {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                                   "resource::AssetType::Texture||", "resource::AssetType::HDR;",
                                   "asset::isSameAsset(notification.path,imagePath)", "releaseImage();",
                                   "loadImageAsync();", "startChannelBuild(channelView);"});
        CHECK(contains(bodyOf(code, "ImagePreviewWindow::~ImagePreviewWindow()", "voidImagePreviewWindow::draw("),
                       "unsubscribe(assetReloadToken);"));
        const std::string release = bodyOf(code, "voidImagePreviewWindow::releaseImage(", "voidImagePreviewWindow::switchToImage(");
        for (const char* setting : {"zoom=", "selectedMipLevel=", "channelView="})
        {
            CAPTURE(setting);
            CHECK_FALSE(contains(release, setting));
        }
    }

    struct MipNumbers
    {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t dataSize = 0;
        uint32_t bytes = 0; // what the file really holds
    };

    // The numbers of a small texture or HDR file. A case damages one of them.
    struct TextureFile
    {
        uint32_t minorVersion = AssetFormatVersion::minor;
        uint32_t width = 2;
        uint32_t height = 2;
        uint32_t channels = 4;
        uint32_t mipLevels = 2;
        TextureCompressionFormat format = TextureCompressionFormat::BC7;
        MipNumbers first{2, 2, 16, 16};
        MipNumbers second{1, 1, 16, 16};

        void write(const fs::path& path) const
        {
            namespace endian = resource::endian;
            std::ofstream file(path, std::ios::binary);
            endian::writeLE<uint8_t>(file, 0);
            endian::writeLE<uint32_t>(file, AssetFormatVersion::major);
            endian::writeLE<uint32_t>(file, minorVersion);
            endian::writeLE<uint32_t>(file, AssetFormatVersion::patch);
            endian::writeLE<uint32_t>(file, width);
            endian::writeLE<uint32_t>(file, height);
            endian::writeLE<uint32_t>(file, channels);
            endian::writeLE<uint32_t>(file, mipLevels);
            endian::writeLE<uint8_t>(file, static_cast<uint8_t>(format));
            for (const MipNumbers& mip : {first, second})
            {
                endian::writeLE<uint32_t>(file, mip.width);
                endian::writeLE<uint32_t>(file, mip.height);
                endian::writeLE<uint32_t>(file, mip.dataSize);
                file << std::string(mip.bytes, 'x');
            }
        }
    };

    std::vector<std::string> errorsSince(uint64_t since)
    {
        std::vector<std::string> lines;
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        for (const util::LogEntry& entry : util::imguiConsoleBuffer)
        {
            if (entry.sequenceNumber >= since && entry.level == util::LogLevel::Error)
                lines.push_back(entry.message);
        }
        return lines;
    }

    // The most memory that this process ever had.
    size_t peakMemory()
    {
        PROCESS_MEMORY_COUNTERS counters{};
        counters.cb = sizeof(counters);
        REQUIRE(K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)));
        return counters.PeakPagefileUsage;
    }

    TEST_CASE("VK-1973: a texture that cannot be read says why, in the answer and in the log")
    {
        const TempFolder folder("VertexForge_VK1973_Reasons");
        for (const bool hdr : {false, true})
        {
            CAPTURE(hdr);
            const fs::path file = folder.dir / (hdr ? "sky.vfHdr" : "wall.vfImage");
            const std::string path = file.generic_string();
            const auto mipsOf = [&](std::string& reason)
            {
                return hdr ? resource::TextureResource::loadHDR(path, &reason).mipData.size()
                           : resource::TextureResource::loadTexture(path, &reason).mipData.size();
            };
            const auto refused = [&](const char* expected)
            {
                CAPTURE(expected);
                const uint64_t since = util::logSequenceCounter.load();
                std::string reason;
                CHECK(mipsOf(reason) == 0);
                CHECK(contains(reason, expected));

                const std::vector<std::string> lines = errorsSince(since);
                REQUIRE(lines.size() == 1);
                CHECK(contains(lines[0], path.c_str()));
                CHECK(contains(lines[0], expected));
            };

            refused("missing");
            TextureFile{}.write(file);
            std::string reason;
            CHECK(mipsOf(reason) == 2);
            CHECK(reason.empty());

            TextureFile{.minorVersion = AssetFormatVersion::minor + 1}.write(file);
            refused("Re-import required");
            TextureFile{.width = 0}.write(file);
            refused("0x2 is no valid size");
            TextureFile{.channels = 9}.write(file);
            refused("9 channels");
            TextureFile{.mipLevels = 4000000000u}.write(file);
            refused("4000000000 mip levels");
            TextureFile{.width = 4, .height = 4, .mipLevels = 3, .first = {4, 4, 16, 16}, .second = {2, 2, 16, 16}}.write(file);
            refused("mip level 2 is damaged or cut off");
            TextureFile{.second = {1, 1, 16, 5}}.write(file);
            refused("mip level 1 is damaged or cut off");
            TextureFile{.second = {1, 1, 4000000000u, 16}}.write(file); // refused before it takes 4 GB
            refused("mip level 1 is damaged or cut off");
        }

        const fs::path file = folder.dir / "large.vfImage";
        TextureFile{.width = 16385}.write(file);
        std::string reason;
        CHECK(resource::TextureResource::loadTexture(file.generic_string(), &reason).mipData.empty());
        CHECK(contains(reason, "16385x2 is larger than 16384x16384"));
    }

    // The GPU copies as many bytes as size and format need. With fewer in the file it read past the staging buffer.
    TEST_CASE("VK-1973: a mip level without the pixels that the GPU copies is refused")
    {
        constexpr auto Raw = TextureCompressionFormat::Uncompressed;
        constexpr auto BC7 = TextureCompressionFormat::BC7;
        constexpr auto BC6H = TextureCompressionFormat::BC6H;
        constexpr uint32_t max = 0xFFFFFFFFu;
        constexpr uint32_t half = 0x80000000u;
        enum Reader { Image, Hdr, Stream };
        struct Case
        {
            std::initializer_list<Reader> readers;
            TextureFile file;
            const char* problem; // empty: the file is good
        };
        const Case cases[] = {
            {{Image, Stream}, {.width = 5, .height = 9, .format = BC7, .first = {5, 9, 96, 96}, .second = {2, 4, 16, 16}}, ""},
            {{Hdr}, {.width = 5, .height = 9, .format = BC6H, .first = {5, 9, 96, 96}, .second = {2, 4, 16, 16}}, ""},
            {{Hdr}, {.format = Raw, .first = {2, 2, 64, 64}, .second = {1, 1, 16, 16}}, ""},
            // The data size of an uncompressed .vfImage says nothing: older files have 0 there.
            {{Image, Stream}, {.format = Raw, .first = {2, 2, 0, 16}, .second = {1, 1, 0, 4}}, ""},
            // Vulkan allows no level after the first 1x1 one. Such a file loads without them.
            {{Image, Hdr, Stream}, {.mipLevels = 3}, ""},
            {{Image, Hdr, Stream}, {.width = 1, .mipLevels = 16, .first = {1, 2, 16, 16}}, ""},
            {{Image, Hdr, Stream}, {.height = 1, .mipLevels = 16, .first = {2, 1, 16, 16}}, ""},

            {{Image, Stream}, {.width = 4096, .height = 4096, .format = BC7, .first = {4096, 4096, 16, 16}},
             "mip level 0 has 16 bytes, too few for 4096x4096"},
            {{Image, Stream}, {.width = 5, .height = 9, .format = BC7, .first = {5, 9, 95, 95}, .second = {2, 4, 16, 16}},
             "mip level 0 has 95 bytes, too few for 5x9"},
            {{Image, Hdr, Stream}, {.second = {1, 1, 15, 15}}, "mip level 1 has 15 bytes, too few for 1x1"},
            {{Image, Hdr, Stream}, {.second = {1, 1, 0, 0}}, "mip level 1 has 0 bytes, too few for 1x1"},
            {{Hdr}, {.width = 5, .height = 9, .format = BC6H, .first = {5, 9, 80, 80}, .second = {2, 4, 16, 16}},
             "mip level 0 has 80 bytes, too few for 5x9"},
            {{Hdr}, {.format = Raw, .first = {2, 2, 16, 16}}, "mip level 0 has 16 bytes, too few for 2x2"},
            {{Hdr}, {.format = Raw, .first = {2, 2, 64, 64}, .second = {1, 1, 4, 4}},
             "mip level 1 has 4 bytes, too few for 1x1"},
            {{Image, Stream}, {.format = Raw, .first = {2, 2, 16, 16}, .second = {1, 1, 4, 3}},
             "mip level 1 is damaged or cut off"},
            {{Image, Stream}, {.width = 16384, .height = 16384, .format = Raw, .first = {16384, 16384, 1u << 30, 16}},
             "mip level 0 is damaged or cut off"},

            // The copy region of a level has to fit into the image.
            {{Image, Hdr, Stream}, {.first = {4, 4, 16, 16}}, "mip level 0 is 4x4 instead of 2x2"},
            {{Image, Hdr, Stream}, {.first = {2, 1, 16, 16}}, "mip level 0 is 2x1 instead of 2x2"},
            {{Image, Hdr, Stream}, {.second = {2, 1, 16, 16}}, "mip level 1 is 2x1 instead of 1x1"},

            {{Image, Hdr, Stream}, {.format = static_cast<TextureCompressionFormat>(7)}, "compression format 7 is not known"},

            // As bytes these sizes are 0 in 64 bits, the last one in 32 bits.
            {{Hdr}, {.width = half, .height = half, .format = Raw, .first = {half, half, 16, 16}}, "too few for"},
            {{Hdr, Stream}, {.width = max, .height = max, .format = BC6H, .first = {max, max, 16, 16}}, "too few for"},
            {{Stream}, {.width = half, .height = half, .format = Raw, .first = {half, half, 0, 16}}, "cut off"},
            {{Stream}, {.width = 65536, .height = 16384, .format = Raw, .first = {65536, 16384, 0, 16}}, "cut off"},
        };

        const TempFolder folder("VertexForge_VK1973_Mips");
        const std::string path = (folder.dir / "texture.bin").generic_string();
        const size_t peakBefore = peakMemory();
        for (size_t i = 0; i < std::size(cases); ++i)
        {
            const Case& c = cases[i];
            c.file.write(path);
            for (const Reader reader : c.readers)
            {
                CAPTURE(i);
                CAPTURE(static_cast<int>(reader));
                CAPTURE(std::string(c.problem));
                const uint64_t since = util::logSequenceCounter.load();
                size_t levels = 0;
                uint32_t announced = 0; // what the GPU image gets
                if (reader == Image)
                {
                    const auto texture = resource::TextureResource::loadTexture(path);
                    levels = texture.mipData.size();
                    announced = texture.mipLevels;
                }
                if (reader == Hdr)
                {
                    const auto texture = resource::TextureResource::loadHDR(path);
                    levels = texture.mipData.size();
                    announced = texture.mipLevels;
                }
                if (reader == Stream)
                {
                    std::vector<resource::MipLevelData> mips;
                    const auto stream = resource::TextureStreamResource::openStream(path);
                    if (stream) announced = stream->getHeader().mipLevels;
                    if (stream && stream->readMipRange(0, announced - 1, mips)) levels = mips.size();
                }

                const std::vector<std::string> errors = errorsSince(since);
                if (*c.problem == 0)
                {
                    CHECK(levels == 2);
                    CHECK(announced == 2);
                    CHECK(errors.empty());
                    continue;
                }
                CHECK(levels == 0);
                REQUIRE(errors.size() == 1);
                CHECK(contains(errors[0], path.c_str()));
                CHECK(contains(errors[0], c.problem));
            }
        }
        // 16384x16384 pixels are 1 GB. Seen when no earlier test took as much.
        CHECK(peakMemory() - peakBefore < 256u * 1024 * 1024);

        // Also when the file has all of the 4 GB: a level counts its bytes in 32 bits.
        std::istringstream file("x");
        const resource::TextureMipLayout layout{65536, 16384, Raw};
        CHECK(contains(layout.problem(file, uint64_t{1} << 40, 0, 65536, 16384, 0), "cut off"));
    }

    TEST_CASE("VK-1900: a tool that overwrites a texture keeps its GUID")
    {
        const TempFolder folder("VertexForge_VK1900_Generated");
        const std::string path = (folder.dir / "height.vfImage").generic_string();
        std::ofstream(fs::path(path), std::ios::binary) << "asset";
        const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(path);

        windows::writeGeneratedTextureMeta(path, "procedural://heightmap");
        const auto first = asset::AssetMetadataSerializer::load(metaPath);
        REQUIRE(first.has_value());
        CHECK(first->guid.isValid());
        CHECK((first->type == resource::AssetType::Texture));
        CHECK(first->importSourcePath == "procedural://heightmap");
        CHECK_FALSE(first->importTimestamp.empty());

        SUBCASE("the .vfmeta is there")
        {
            windows::writeGeneratedTextureMeta(path, "imageprocessing://background-removal");
            const auto second = asset::AssetMetadataSerializer::load(metaPath);
            REQUIRE(second.has_value());
            CHECK((second->guid == first->guid));
            CHECK(second->importSourcePath == "imageprocessing://background-removal");
        }
        SUBCASE("only the asset database knows it")
        {
            auto& database = asset::AssetDatabase::instance();
            database.registerAssetWithGUID(first->guid, path, resource::AssetType::Texture);
            fs::remove(metaPath);
            windows::writeGeneratedTextureMeta(path, "procedural://heightmap");
            const auto second = asset::AssetMetadataSerializer::load(metaPath);
            database.unregisterAsset(first->guid);
            REQUIRE(second.has_value());
            CHECK((second->guid == first->guid));
        }
        SUBCASE("an unreadable .vfmeta is left alone")
        {
            std::ofstream(metaPath, std::ios::binary | std::ios::trunc) << "not json";
            windows::writeGeneratedTextureMeta(path, "procedural://heightmap");
            CHECK(repo_scan::readFile(metaPath) == "not json");
        }
    }

    TEST_CASE("VK-1900: a tool announces the texture it wrote as an import")
    {
        std::vector<services::ImportResult> results;
        const events::ScopedSubscription subscription(
            events::EventDispatcher::instance().subscribe<events::resource::ImportCompletedNotification>(
                [&results](const events::resource::ImportCompletedNotification& n) { results = n.results; }));
        windows::publishGeneratedTexture("D:/g/height.vfImage", "procedural://heightmap");
        REQUIRE(results.size() == 1);
        CHECK(results[0].success);
        CHECK(results[0].outputPath == "D:/g/height.vfImage");
        CHECK((results[0].assetType == resource::AssetType::Texture));

        // On the main thread, after the export finished, also when the window was closed meanwhile.
        for (const char* file : {"editor/windows/procedural/HeightmapGeneratorWindow.cpp",
                                 "editor/windows/imageprocessing/BackgroundRemovalWindow.cpp"})
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            CHECK_FALSE(contains(code, "AssetGUID::generate()"));
            checkInOrder(code, {"::draw(){", "if(exporting)pollExport();", "if(!visible)return;"});
            checkInOrder(code, {"::pollExport(){", "exportFuture.get();", "if(success){",
                                "publishGeneratedTexture(pendingExportPath,GENERATED_SOURCE);"});
        }

        // MCP terrain_generate_heightmap may overwrite a heightmap that is on screen.
        const std::string job = compactSource("editor/handlers/HeightmapGenerationHandler.cpp");
        CHECK_FALSE(contains(job, "AssetGUID::generate()"));
        CHECK_FALSE(contains(job, "AssetSavedNotification"));
        checkInOrder(job, {"resource::replaceFileAtomically(tempPath,job.target)",
                           "windows::writeGeneratedTextureMeta(job.target.string(),generatedSource);",
                           "voidHeightmapGenerationHandler::collectFinishedJob(){", "if(done){vfLogInfo(",
                           "if(done){windows::publishGeneratedTexture(outputPath,generatedSource);"});
    }
}
