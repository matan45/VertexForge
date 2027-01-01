#include <doctest.h>

#include <core/BindlessConstants.hpp>
#include <core/GraphicsConstants.hpp>
#include <core/RetryTable.hpp>
#include <core/TextureFileMatch.hpp>
#include <core/TextureKey.hpp>
#include <render/gpudriven/scene/SceneUpdateDelay.hpp>

#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <unordered_set>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1923: one file drawn as colour and as data shared one image, in the colour space of whoever came first.
// VK-1926: a released texture gave its bindless slot away while the GPU still read it.
// What needs no device is tested directly, the calls that need one are pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using core::TextureKey;

    // Without comments and without any whitespace, so the checks survive reformatting.
    std::string compactFile(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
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

    bool contains(const std::string& code, const std::string& text) { return code.find(text) != std::string::npos; }

    const std::string GPU_DRIVEN = "VFEngine/graphics/render/gpudriven/";
}

TEST_SUITE("TextureSlots")
{
    TEST_CASE("VK-1923: one file in two colour spaces has two keys")
    {
        const TextureKey colour("D:/g/rock.vfImage", true);
        const TextureKey data("D:/g/rock.vfImage", false);

        CHECK_FALSE(colour == data);
        CHECK(colour.text() != data.text());
        CHECK(colour == TextureKey("D:/g/rock.vfImage", true));
        CHECK((std::unordered_set<TextureKey>{colour, data, colour}.size() == 2));

        CHECK(colour.path() == "D:/g/rock.vfImage");
        CHECK(data.path() == "D:/g/rock.vfImage");
        CHECK(colour.srgb());
        CHECK_FALSE(data.srgb());
        CHECK((colour.format() == vk::Format::eR8G8B8A8Srgb));
        CHECK((data.format() == vk::Format::eR8G8B8A8Unorm));
        CHECK(colour.text().ends_with(".vfImage")); // who owns the texture is read from the key

        const TextureKey odd("s:/rock.vfImage", false);
        CHECK(odd.path() == "s:/rock.vfImage");
        CHECK_FALSE(odd.srgb());
        CHECK(TextureKey("", true).path().empty());
        CHECK(odd.pathView() == "s:/rock.vfImage");
    }

    TEST_CASE("VK-1923: a file is found by the GUID that its copies were loaded with")
    {
        auto& database = asset::AssetDatabase::instance();
        const std::string path = "C:/VK1923/moved/rock.vfImage";
        const asset::AssetGUID rock = asset::AssetGUID::generate();
        database.registerAssetWithGUID(rock, path, resource::AssetType::Texture);
        CHECK((core::TextureFileMatch::guidOf("c:\\vk1923\\Moved\\rock.vfImage") == rock));
        CHECK_FALSE(core::TextureFileMatch::guidOf("C:/VK1923/moss.vfImage").isValid());
        const core::TextureFileMatch file(path);
        database.unregisterAsset(rock);

        CHECK(file.matches(TextureKey(path, true), rock));
        CHECK(file.matches(TextureKey("C:/VK1923/before/rock.vfImage", false), rock)); // loaded before the file was moved
        CHECK_FALSE(file.matches(TextureKey("C:/VK1923/moss.vfImage", true), asset::AssetGUID::generate()));
        CHECK(file.matches(TextureKey(path, true), asset::AssetGUID::generate())); // the asset got another GUID since
        // Deleted and imported again: a new GUID, and the copy was loaded under another spelling.
        CHECK(file.matches(TextureKey("c:\\vk1923\\Moved\\Rock.vfimage", true), asset::AssetGUID::generate()));
        CHECK_FALSE(file.matches(TextureKey("C:/VK1923/other/rock.vfImage", true), asset::AssetGUID::generate()));

        // The database did not know the file when it was loaded.
        const asset::AssetGUID unknown;
        CHECK(file.matches(TextureKey("c:\\vk1923\\Moved\\rock.vfImage", true), unknown));
        CHECK_FALSE(file.matches(TextureKey("C:/VK1923/moss.vfImage", true), unknown));
        CHECK_FALSE(core::TextureFileMatch("C:/VK1923/a.vfImage").matches(TextureKey("C:/VK1923/b.vfImage", true), unknown));
    }

    TEST_CASE("VK-1923: a release looks one GUID up, however many textures and materials there are")
    {
        const std::string scene = compactFile(GPU_DRIVEN + "GPUDrivenRendererScene.cpp");
        const std::string release = bodyOf(scene, "voidGPUDrivenRenderer::releaseTextureAsset(", "voidGPUDrivenRenderer::");
        checkInOrder(release, {"constcore::TextureFileMatchfile(texturePath);",
                               "core::TextureKey(texturePath,true),core::TextureKey(texturePath,false)",
                               "textureStreamManager->keysOf(file)", "materials.textureCache->keysOf(file)",
                               "namesTexture(pbrValues,isReleased)"});
        CHECK_FALSE(contains(release, "isSameAsset("));
        CHECK_FALSE(contains(release, "forgetFailed("));

        const std::string streamer = compactFile(GPU_DRIVEN + "scene/TextureStreamManager.cpp");
        CHECK(contains(streamer, "out.guid=core::TextureFileMatch::guidOf(key.path());"));
        CHECK(contains(bodyOf(streamer, "TextureStreamManager::keysOf(", "TextureStreamManager::"),
                       "if(file.matches(key,texture.guid))"));
    }

    TEST_CASE("VK-1923: a material's descriptor set is not freed under the frames that draw with it")
    {
        const std::string cache = compactFile("VFEngine/graphics/render/material/MaterialTextureCache.cpp");
        checkInOrder(bodyOf(cache, "voidMaterialTextureCache::invalidateMaterialDescriptorSet(", "voidMaterialTextureCache::"),
                     {"if(it!=materialDescriptorSets.end())", "waitIdle();", "freeDescriptorSets("});
        CHECK(contains(bodyOf(cache, "MaterialTextureCache::keysOf(", "MaterialTextureCache::"),
                       "if(file.matches(key,cached.guid))"));
        CHECK(contains(cache, "CachedTexture{std::move(texture),core::TextureFileMatch::guidOf(path)}"));
        CHECK(contains(bodyOf(cache, "boolMaterialTextureCache::reloadTexture(", "MaterialTextureCache::"),
                       "cached.guid=core::TextureFileMatch::guidOf(key.path());"));
    }

    TEST_CASE("VK-1923: the texture resolver only reads, because several threads ask it at once")
    {
        const std::string scene = compactFile(GPU_DRIVEN + "GPUDrivenRendererScene.cpp");
        const std::string resolver = bodyOf(scene, "GPUDrivenRenderer::createTextureResolver(){", "GPUDrivenRenderer::");
        CHECK(contains(resolver, "constautoit=materials.pbrCache.find(materialPath);"));
        CHECK_FALSE(contains(resolver, "emplace("));
        CHECK_FALSE(contains(resolver, "pbrCache["));
        // Every drawn material has its entry before, also one that cannot be loaded.
        checkInOrder(bodyOf(scene, "voidGPUDrivenRenderer::registerMaterialTextures(", "GPUDrivenRenderer::"),
                     {"materials.pbrCache.try_emplace(materialPath);", "failedMaterials.blocked(materialPath,now))return;",
                      "if(!loadMaterialValues(materialPath,pbrValues))", "materials.pbrCache.insert_or_assign("});
    }

    TEST_CASE("VK-1923: every texture table is keyed by path and colour space")
    {
        for (const char* file : {"render/material/MaterialTextureCache.hpp", "render/decal/DecalPipeline.hpp",
                                 "render/gpudriven/scene/TextureStreamManager.hpp", "render/gpudriven/GPUDrivenRenderer.hpp"})
        {
            CAPTURE(file);
            const std::string code = compactFile(std::string("VFEngine/graphics/") + file);
            CHECK(contains(code, "std::unordered_map<core::TextureKey,"));
            CHECK_FALSE(contains(code, "std::unordered_map<std::string,std::unique_ptr<core::Texture>>"));
        }

        // SVT keeps one image per pool, and releasing one must leave the other alone.
        const std::string svt = compactFile("VFEngine/graphics/render/virtualtexture/svt/SVTManager.cpp");
        checkInOrder(bodyOf(svt, "voidSVTManager::unregisterTexture(conststd::string&path,boolsrgb)", "voidSVTManager::"),
                     {"uint32_t&slot=it->second[srgb?0u:1u];", "if(slot==VT_INVALID_TILE)return;", "++epoch;",
                      "unregisterImageInternal(slot);", "pathToImage.erase(it);"});
    }

    TEST_CASE("VK-1927: a failed file is tried again after 1, 2, 4 ... 30 seconds, and at once after a reimport")
    {
        using std::chrono::milliseconds;
        core::RetryTable<std::string> retries;
        core::RetryTable<std::string>::TimePoint now{};
        CHECK_FALSE(retries.blocked("a", now));

        for (const int seconds : {1, 2, 4, 8, 16, 30, 30, 30})
        {
            CAPTURE(seconds);
            retries.failed("a", now);
            CHECK(retries.blocked("a", now + milliseconds(seconds * 1000 - 1)));
            now += milliseconds(seconds * 1000);
            CHECK_FALSE(retries.blocked("a", now));
        }
        CHECK_FALSE(retries.blocked("b", now));

        const auto isA = [](const std::string& key) { return key == "a"; };
        retries.failed("a", now);
        retries.failed("b", now);
        CHECK(retries.any(isA));
        CHECK(retries.forgetIf(isA) == 1);
        CHECK(retries.forgetIf(isA) == 0);
        CHECK_FALSE(retries.any(isA));
        CHECK_FALSE(retries.blocked("a", now));
        CHECK(retries.blocked("b", now));

        // It starts at one second again.
        retries.failed("a", now);
        CHECK_FALSE(retries.blocked("a", now + milliseconds(1000)));
        retries.forget("b");
        CHECK_FALSE(retries.blocked("b", now));
    }

    TEST_CASE("VK-1926: a released slot is handed out by the third scene update")
    {
        static_assert(core::MAX_FRAMES_IN_FLIGHT == 2);
        render::gpudriven::SceneUpdateDelay<int> delay;
        std::vector<int> ready;
        const auto update = [&] { delay.onSceneUpdate([&](int value) { ready.push_back(value); }); };

        update();
        delay.hold(1);
        delay.hold(2);
        update();
        delay.hold(3);
        update();
        CHECK(ready.empty());
        update();
        CHECK((ready == std::vector<int>{1, 2}));
        update();
        CHECK((ready == std::vector<int>{1, 2, 3}));
        update();
        CHECK(ready.size() == 3);

        delay.hold(4);
        ready.clear();
        delay.releaseAll([&](int value) { ready.push_back(value); });
        CHECK((ready == std::vector<int>{4}));
        for (int i = 0; i < 4; ++i) update();
        CHECK(ready.size() == 1);
    }

    TEST_CASE("VK-1926: the table may be written while frames are in flight, and a used slot is not given away")
    {
        const std::string table = compactFile(GPU_DRIVEN + "scene/BindlessTextureManager.cpp");
        CHECK(contains(table, "vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending"));
        CHECK(contains(compactFile("VFEngine/graphics/core/Device.cpp"),
                       "vulkan12Features.descriptorBindingUpdateUnusedWhilePending=VK_TRUE;"));

        const std::string release = bodyOf(table, "voidBindlessTextureManager::releaseTexture(", "BindlessTextureManager::");
        CHECK(contains(release, "releasedSlots.hold(it->second);"));
        CHECK_FALSE(contains(release, "freeIndices"));

        const std::string scene = compactFile(GPU_DRIVEN + "GPUDrivenRendererScene.cpp");
        const std::string asset = bodyOf(scene, "voidGPUDrivenRenderer::releaseTextureAsset(", "voidGPUDrivenRenderer::");
        CHECK_FALSE(contains(asset, "bindlessTextures->unregisterTexture("));
        checkInOrder(asset, {"textureStreamManager->isPinned(key)", "textureStreamManager->releaseTexture(key);",
                             "materials.textureCache->unloadTexture(key);", "bindlessTextures->updateTexture(slot,",
                             "bindlessTextures->releaseTexture(key.text());"});

        // The slots that are due come back before anything asks for one, and the distances count for this plan.
        checkInOrder(bodyOf(scene, "voidGPUDrivenRenderer::updateScene(", "createTextureResolver();"),
                     {"bindlessTextures->onSceneUpdate();", "renderTextureSlots.onSceneUpdate(",
                      "registerSceneMaterialTextures(drawnMaterials);", "reportMaterialDistances(drawnMaterials);",
                      "if(textureStreamManager->update())invalidateTerrainLayerData();"});
    }

    TEST_CASE("VK-1926: a slot in use gets its new image right after the wait for the graphics queue")
    {
        const std::string code = compactFile(GPU_DRIVEN + "scene/TextureStreamManagerUpdate.cpp");
        checkInOrder(bodyOf(code, "boolTextureStreamManager::buildImages(", "TextureStreamManager::update("),
                     {"device.submitGraphics(submitInfo);", "device.waitGraphicsIdle();",
                      "bindlessTextures.updateTexture(texture.bindlessIndex,", "retireImage(texture.gpu);",
                      "texture.gpu=images[i];"});
        // Its image lives as long as the slot is held back.
        checkInOrder(bodyOf(compactFile(GPU_DRIVEN + "scene/TextureStreamManager.cpp"),
                            "boolTextureStreamManager::releaseTexture(", "TextureStreamManager::reloadTexture("),
                     {"bindlessTextures.releaseTexture(key.text());", "releasedImages.hold(it->second.gpu);",
                      "textures.erase(it);"});
    }

    TEST_CASE("VK-1927: neither a failed read nor another image holds back a texture that gets smaller")
    {
        const std::string code = compactFile(GPU_DRIVEN + "scene/TextureStreamManagerUpdate.cpp");
        const std::string apply = bodyOf(code, "boolTextureStreamManager::applyPlan(", "voidTextureStreamManager::startReads(");
        checkInOrder(apply, {"if(texture.targetMip>texture.residentMip&&!failedImages.blocked(key,now))",
                             "for(MipRead&read:completedReads)", "constboolallBuilt=buildImages(steps);",
                             "if(!allBuilt&&(steps.size()==1||!buildImages({&step,1})))",
                             "failedImages.failed(*step.key,now);continue;"});
        CHECK_FALSE(contains(apply, "retries.blocked("));
        // A finer one needs both the file and the memory.
        CHECK(contains(code, "!retries.blocked(key,now)&&!failedImages.blocked(key,now)"));
    }

    TEST_CASE("VK-1926: the foliage palette asks for its slots every frame, and reads the registry on the main thread")
    {
        const std::string code = compactFile(GPU_DRIVEN + "GPUDrivenRendererVegetation.cpp");
        const std::string dispatch = bodyOf(code, "voidGPUDrivenRenderer::dispatchGrassCompute(", "GPUDrivenRenderer::renderGrassDraw(");
        checkInOrder(dispatch, {"constboolslotsChanged=refreshBillboardPalette(visibleTiles);",
                                "if(!slotsChanged&&!needsVegetationUpload(visibleTiles)", "collectBillboardInstances("});
        CHECK_FALSE(contains(dispatch, "autoLoadBillboardPaletteFromECS"));
        CHECK_FALSE(contains(bodyOf(code, "voidGPUDrivenRenderer::updateVegetationStreaming(", "voidGPUDrivenRenderer::"),
                             "autoLoadBillboardPaletteFromECS"));
        CHECK(contains(bodyOf(compactFile("VFEngine/graphics/controllers/offscreen/FramePreparationSystemData.cpp"),
                              "voidFramePreparationSystem::prepareSceneData(", "voidFramePreparationSystem::"),
                       "gpuDriven->autoLoadBillboardPaletteFromECS();"));
    }

    TEST_CASE("VK-1962: the depth prepass reads paged textures, after this frame's pages are there")
    {
        const std::string shader = compactFile("resources/shaders/depthprepass/frag_depth_prepass.glsl");
        // The terrain compiles the same file without either macro: another set 1.
        const std::string paged = bodyOf(bodyOf(shader, "#ifdefALBEDO_PREPASS", "voidmain("), "#ifdefSVT_ENABLED", "#endif");
        CHECK(contains(paged, "layout(std430,set=1,binding=3)readonlybufferSVTPageTable"));
        CHECK(contains(paged, "layout(std430,set=1,binding=5)readonlybufferSVTImageInfoBuffer"));
        CHECK(contains(shader, "if(index!=INVALID_TEXTURE_INDEX&&(index&SVT_TAG_BIT)!=0u)")); // no texture has the bit too
        CHECK_FALSE(contains(shader, "VT_FEEDBACK"));

        const std::string pipeline = compactFile("VFEngine/graphics/render/occlusion/DepthPrepassPipeline.cpp");
        CHECK(contains(bodyOf(pipeline, "voidDepthPrepassPipeline::createScenePipeline(", "voidDepthPrepassPipeline::"),
                       "if(mode.albedo&&mode.pagedAlbedo)sceneShader->addMacroDefinition(\"SVT_ENABLED\");"));
        CHECK_FALSE(contains(bodyOf(pipeline, "voidDepthPrepassPipeline::createTerrainPipeline(",
                                    "voidDepthPrepassPipeline::"), "SVT_ENABLED"));

        const std::string draw = compactFile("VFEngine/graphics/render/RenderPassHandlerDraw.cpp");
        const size_t upload = draw.find("updateAndUploadSVT(");
        REQUIRE(upload != std::string::npos);
        CHECK(draw.find("updateAndUploadSVT(", upload + 1) == std::string::npos);
        CHECK(upload < draw.find("renderDepthPrepass("));
    }

    TEST_CASE("VK-1927: the shaders sample every slot that the table can hand out")
    {
        const std::string limit =
            "constuintMAX_BINDLESS_TEXTURES=" + std::to_string(core::MAX_BINDLESS_TEXTURES) + "u;";
        for (const char* shader : {"gpudriven/mesh_shader_gpudriven.glsl", "depthprepass/frag_depth_prepass.glsl"})
        {
            CAPTURE(shader);
            const std::string code = compactFile(std::string("resources/shaders/") + shader);
            CHECK(contains(code, limit));
            CHECK(contains(code, "boolisValidTexture(uintindex){returnindex<MAX_BINDLESS_TEXTURES;}"));
            CHECK_FALSE(contains(code, "4096u"));
            CHECK_FALSE(contains(code, "index!=0xFFu")); // slot 255 is a texture like any other
        }
        CHECK(contains(compactFile("resources/shaders/vegetation/frag_grass.glsl"),
                       "if(inTexIndex<" + std::to_string(core::MAX_BINDLESS_TEXTURES) + "u)"));
    }

    TEST_CASE("VK-1985: an SVT atlas is created with the first texture paged into it")
    {
        const std::string svt = compactFile("VFEngine/graphics/render/virtualtexture/svt/SVTManager.cpp");
        CHECK_FALSE(contains(bodyOf(svt, "voidSVTManager::init(", "voidSVTManager::"), "VTPhysicalPool"));
        // A texture that is refused for another reason creates no atlas, and one without an atlas takes no page-table block.
        checkInOrder(bodyOf(svt, "uint32_tSVTManager::registerTexture(", "SVTManager::"),
                     {"pinCount>VT_MAX_PIN_PAGES", "if(!ensurePool(poolId))returnVT_INVALID_TILE;",
                      "pageTable->allocateBlock(", "pools[poolId].pool->getPoolDim();"});
        // Nobody else may assume that a pool has its atlas.
        checkInOrder(bodyOf(svt, "voidSVTManager::submitReadJobs(", "SVTManager::"),
                     {"if(!P.pool)continue;", "P.pool->freeTileCount();"});
        CHECK(contains(svt, "if(poolId<pools.size()&&pools[poolId].pool)"));

        // The slot is asked for when the table may be full already. An image without it would sample slot 0xFFFFFFFF.
        const std::string scene = compactFile(GPU_DRIVEN + "GPUDrivenRendererScene.cpp");
        checkInOrder(bodyOf(scene, "boolGPUDrivenRenderer::registerSVTAtlas(", "GPUDrivenRenderer::"),
                     {"bindlessTextures->registerTexture(", "if(atlasIdx==INVALID_TEXTURE_INDEX)returnfalse;",
                      "bindlessTextures->updateTexture(atlasIdx,", "svtManager->setAtlasBindlessIndex(poolId,atlasIdx);"});
        checkInOrder(bodyOf(scene, "boolGPUDrivenRenderer::registerMaterialTexture(", "GPUDrivenRenderer::"),
                     {"svtManager->registerTexture(", "!registerSVTAtlas(key.srgb()?0u:1u)", "svtManager->unregisterTexture(",
                      "tagged=INVALID_TEXTURE_INDEX;", "svtTaggedIndices[key]=tagged;"});
    }

    TEST_CASE("VK-1985: the terrain is drawn without the RVT while the GPU has no room for it")
    {
        const std::string code = compactFile(GPU_DRIVEN + "GPUDrivenRendererTerrain.cpp");
        const std::string create = "std::make_unique<TerrainRVTManager>(device)";
        REQUIRE(contains(code, create));
        CHECK(code.find(create) == code.rfind(create));
        checkInOrder(bodyOf(code, "boolGPUDrivenRenderer::createTerrainRVT(", "GPUDrivenRenderer::"),
                     {"if(!terrainRVTPause.mayTry(vtCache.rvtPoolBudgetMB,", "try{autocreated=std::make_unique<TerrainRVTManager>(device);",
                      "created->init(", "terrainRVT=std::move(created);}catch(conststd::exception&e){",
                      "terrainRVTPause.refused(vtCache.rvtPoolBudgetMB,"});

        // The pipeline follows in every frame, also while the pause lasts. The descriptors need the manager.
        checkInOrder(bodyOf(code, "voidGPUDrivenRenderer::updateTerrain(", "voidGPUDrivenRenderer::"),
                     {"constboolcreated=boundsValid&&!terrainRVT&&createTerrainRVT(visibleTiles);",
                      "if(boundsValid)syncTerrainRVTSampling();", "if(created){",
                      "terrain.pipeline->updateRVTSampleResources(", "applyRVTBlendToggle();}"});
        checkInOrder(bodyOf(code, "voidGPUDrivenRenderer::syncTerrainRVTSampling(", "voidGPUDrivenRenderer::"),
                     {"constboolsampled=terrainRVT!=nullptr;", "if(terrain.pipeline->isRVTSampleEnabled()==sampled)return;",
                      "terrain.pipeline->setRVTSampleEnabled(sampled);", "recreateTerrainPipelineForRVT();"});
    }

    TEST_CASE("VK-1985: a terrain pipeline that the GPU refused is built again")
    {
        // A refused RVT rebuilds the pipeline exactly when memory is short, and the old one is gone by then.
        const std::string pipeline = compactFile(GPU_DRIVEN + "terrain/TerrainMeshShaderPipeline.cpp");
        const std::string next = "TerrainMeshShaderPipeline::";
        checkInOrder(bodyOf(pipeline, "voidTerrainMeshShaderPipeline::retryRefusedBuild(", next),
                     {"if(graphicsPipeline||!pipelineLayout||!buildPause.mayTry(0,RefusalPause::Clock::now()))return;",
                      "buildGraphicsPipeline(colorFormats,depthFormat);"});
        checkInOrder(bodyOf(pipeline, "voidTerrainMeshShaderPipeline::buildGraphicsPipeline(", next),
                     {"try{", "graphicsPipeline=result.pipeline;", "catch(conststd::exception&e){", "buildPause.refused(0,"});
        // The layout tells a refused build from shaders that did not compile, which a retry would compile for ever.
        checkInOrder(bodyOf(pipeline, "voidTerrainMeshShaderPipeline::createTerrainGraphicsPipeline(", next),
                     {"if(!loadTerrainShaders())return;", "pipelineLayout=vkDevice.createPipelineLayout(",
                      "buildGraphicsPipeline(colorFormats,depthFormat);"});
        checkInOrder(bodyOf(pipeline, "voidTerrainMeshShaderPipeline::recreate(", next),
                     {"graphicsPipeline=nullptr;", "pipelineLayout=nullptr;", "createTerrainGraphicsPipeline("});

        // After the last thing in the frame that may rebuild it, with the RVT on or off.
        checkInOrder(bodyOf(compactFile(GPU_DRIVEN + "GPUDrivenRendererTerrain.cpp"), "voidGPUDrivenRenderer::updateTerrain(",
                            "voidGPUDrivenRenderer::"),
                     {"syncTerrainRVTSampling();", "applyRVTBlendToggle();}",
                      "rvtInvalidateAll=false;}}terrain.pipeline->retryRefusedBuild(cachedColorFormats,cachedDepthFormat);"});
    }

    TEST_CASE("VK-1985: the mesh pipelines sample SVT only when its manager was created")
    {
        const std::string scene = compactFile(GPU_DRIVEN + "GPUDrivenRendererScene.cpp");
        checkInOrder(bodyOf(scene, "voidGPUDrivenRenderer::ensureSVTManager(", "GPUDrivenRenderer::"),
                     {"try{autocreated=std::make_unique<SVTManager>(device);", "created->init(",
                      "svtManager=std::move(created);}catch(conststd::exception&e){"});
        checkInOrder(bodyOf(scene, "voidGPUDrivenRenderer::applySVTToggle(", "GPUDrivenRenderer::"),
                     {"ensureSVTManager();", "constboolenable=vtCache.svtEnabled&&svtManager;",
                      "recreateScenePipelinesForSVT();", "if(enable){wireSVTPipelines();"});

        const std::string renderer = compactFile(GPU_DRIVEN + "GPUDrivenRenderer.cpp");
        checkInOrder(renderer, {"ensureSVTManager();", "if(svtManager)meshShaderPipeline->setSVTSampleEnabled(true);",
                                "if(svtManager)transparentMeshShaderPipeline->setSVTSampleEnabled(true);", "wireSVTPipelines();",
                                "if(svtManager)wboitMeshShaderPipeline->setSVTSampleEnabled(true);", "wireSVTPipelines();"});
        CHECK_FALSE(contains(renderer, "vtCache.svtEnabled"));
    }

    TEST_CASE("VK-1985: a virtual texture whose creation failed half way gives its GPU memory back")
    {
        const std::string dir = "VFEngine/graphics/render/virtualtexture/";
        const std::string table = bodyOf(compactFile(dir + "VTPageTable.cpp"), "voidVTPageTable::cleanup(", "voidVTPageTable::");
        const std::string feedback =
            bodyOf(compactFile(dir + "VTFeedbackReadback.cpp"), "voidVTFeedbackReadback::cleanup(", "voidVTFeedbackReadback::");
        const std::string pool = bodyOf(compactFile(dir + "VTPhysicalPool.cpp"), "voidVTPhysicalPool::cleanup(", "initialized=false;");
        const std::string svt = bodyOf(compactFile(dir + "svt/SVTManager.cpp"), "voidSVTManager::cleanup(", "boolSVTManager::");
        for (const std::string& cleanup : {table, feedback, pool, svt})
        {
            CAPTURE(cleanup.substr(0, 40));
            CHECK_FALSE(contains(cleanup, "if(!initialized)return;"));
        }
    }

    TEST_CASE("the SVT image table is uploaded from one copy per frame in flight")
    {
        CHECK(contains(compactFile("VFEngine/graphics/render/virtualtexture/svt/SVTManager.hpp"),
                       "std::array<ImageInfoStaging,core::MAX_FRAMES_IN_FLIGHT>imageInfoStaging"));
        const std::string code = compactFile("VFEngine/graphics/render/virtualtexture/svt/SVTManager.cpp");
        checkInOrder(bodyOf(code, "voidSVTManager::updateAndUpload(", "SVTManager::uploadImageInfo("),
                     {"currentStagingFrame=(currentStagingFrame+1u)%core::MAX_FRAMES_IN_FLIGHT;", "uploadImageInfo(cmd);"});
        checkInOrder(code.substr(code.find("voidSVTManager::uploadImageInfo(")),
                     {"imageInfoStaging[currentStagingFrame];", "std::memcpy(staging.allocation.mappedPtr,",
                      "cmd.copyBuffer(staging.buffer,imageInfoBuffer,"});
    }
}
