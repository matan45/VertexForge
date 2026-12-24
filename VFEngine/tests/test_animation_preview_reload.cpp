#include <doctest.h>

#include "animator/AnimationEventTypes.hpp"
#include "animator/IKTypes.hpp"
#include "animator/SocketTypes.hpp"
#include "controllers/preview/PrefabRigAssetUse.hpp"

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1898: the Animation Preview, the Retargeting preview and the Prefab Rig preview kept the old mesh, skeleton and clip
// after a reimport; only the Mesh Preview listened. Which clips a rig plays is tested directly. The windows and controllers need ImGui and a
// device, so they are pinned as source text.

namespace
{
    namespace fs = std::filesystem;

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

    std::string clipPath(const char* name) { return std::string("C:/project/assets/anim/") + name + ".vfAnim"; }

    asset::AssetRef clipRef(const char* name)
    {
        return asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::generate(), clipPath(name));
    }

    animator::AnimatorState clipState(const char* name)
    {
        animator::AnimatorState state;
        state.animationRef = clipRef(name);
        return state;
    }
}

TEST_SUITE("AnimationPreviewReload")
{
    TEST_CASE("VK-1898: a rig follows every clip its animator plays, and no other")
    {
        animator::AnimatorData data;
        data.graph.states.push_back(clipState("idle"));

        animator::AnimatorState locomotion;
        locomotion.blendTree.emplace();
        for (const char* name : {"walk", "run"})
        {
            animator::BlendTreeEntry entry;
            entry.animationRef = clipRef(name);
            locomotion.blendTree->entries.push_back(entry);
        }
        data.graph.states.push_back(locomotion);

        animator::AnimationLayerData breathing;
        breathing.directClipRef = clipRef("breathe");
        data.layers.push_back(breathing);
        animator::AnimationLayerData upperBody;
        upperBody.graph.states.push_back(clipState("aim"));
        data.layers.push_back(upperBody);

        using controllers::prefabrig::animatorPlaysClip;
        for (const char* name : {"idle", "walk", "run", "breathe", "aim"})
        {
            CAPTURE(name);
            CHECK(animatorPlaysClip(data, clipPath(name)));
        }
        CHECK_FALSE(animatorPlaysClip(data, clipPath("jump")));
        CHECK_FALSE(animatorPlaysClip(data, "")); // the refs a state or layer leaves empty match nothing
        CHECK_FALSE(animatorPlaysClip(animator::AnimatorData{}, clipPath("idle")));
    }

    TEST_CASE("VK-1898: an open Animation Preview loads its clip and mesh again after a reimport")
    {
        const std::string code = compactSource("editor/windows/animation/AnimationPreviewWindow.cpp");
        checkInOrder(bodyOf(code, "AnimationPreviewWindow::AnimationPreviewWindow(", "AnimationPreviewWindow::~AnimationPreviewWindow()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                      "notification.type==resource::AssetType::Animation&&asset::isSameAsset(notification.path,animationPath))clipReloadRequested=true;",
                      "notification.type==resource::AssetType::Mesh&&asset::isSameAsset(notification.path,panelState.meshPath))meshReloadRequested=true;"});
        CHECK(bodyOf(code, "AnimationPreviewWindow::~AnimationPreviewWindow()", "voidAnimationPreviewWindow::draw()")
                  .find("unsubscribe(assetReloadToken);") != std::string::npos);

        // A load in flight may hold the old file, so the request waits for it instead of being dropped. The sockets
        // and IK chains are read after the mesh.
        checkInOrder(bodyOf(code, "voidAnimationPreviewWindow::draw()", "voidAnimationPreviewWindow::initPreviewRenderer()"),
                     {"if(clipReloadRequested&&!loadingInProgress.load()){", "panelState.animationLoaded=false;",
                      "selectedChannel=-1;", "startAsyncLoad();}", "if(meshReloadRequested){reloadMeshForPreview();}",
                      "updateAsyncLoading();", "panelState.meshPath!=lastLoadedMeshPath", "loadAuthoredDataFromMesh(false);"});
        checkInOrder(bodyOf(code, "voidAnimationPreviewWindow::startAsyncLoad()", "voidAnimationPreviewWindow::updateAsyncLoading()"),
                     {"clipReloadRequested=false;", "loadAnimationAsync("});
        checkInOrder(bodyOf(code, "voidAnimationPreviewWindow::reloadMeshForPreview()", "voidAnimationPreviewWindow::startAsyncLoad()"),
                     {"meshReloadRequested=false;", "LoadAnimationPreviewMeshCommand", "loadCmd.meshPath=panelState.meshPath;",
                      "selectedChannel=-1;", "loadAuthoredDataFromMesh(true);", "lastLoadedMeshPath=panelState.meshPath;"});
    }

    TEST_CASE("VK-1898: the reload keeps events, sockets and IK chains that are not saved yet")
    {
        const std::string code = compactSource("editor/windows/animation/AnimationPreviewWindow.cpp");
        checkInOrder(bodyOf(code, "voidAnimationPreviewWindow::updateAsyncLoading()", "voidAnimationPreviewWindow::updateBoneTransformsFromService()"),
                     {"if(animationEvents==savedEvents){animationEvents=animationData.events;}", "savedEvents=animationData.events;"});
        const std::string mesh = bodyOf(code, "voidAnimationPreviewWindow::loadAuthoredDataFromMesh(", "panelState.meshPath);}");
        checkInOrder(mesh, {"if(!keepUnsavedEdits||socketDefinitions==savedSockets){socketDefinitions=skeleton.sockets;}",
                            "socket.boneIndex=skeleton.getBoneIndex(socket.targetBoneName);", // the new mesh may order its bones differently
                            "if(!keepUnsavedEdits||ikChainConfigs==savedIKChains){ikChainConfigs=skeleton.ikChains;}",
                            "savedSockets=std::move(skeleton.sockets);", "savedIKChains=std::move(skeleton.ikChains);"});

        // What "saved" means: the comparison sees every authored field.
        animator::SocketDefinition socket;
        animator::SocketDefinition moved = socket;
        moved.localPosition.x = 0.1f;
        CHECK(socket != moved);
        animator::ik::IKChainConfig chain;
        chain.constraints.resize(1);
        animator::ik::IKChainConfig bent = chain;
        CHECK(chain == bent);
        bent.constraints[0].coneAngle += 0.1f;
        CHECK(chain != bent);
        animator::AnimationEvent event{"Step", 0.25f, ""};
        animator::AnimationEvent late = event;
        late.normalizedTime = 0.5f;
        CHECK(event != late);
    }

    TEST_CASE("The last socket, IK chain and event can be deleted from the file")
    {
        // The save button is drawn for an empty list too.
        const std::string sockets = compactSource("editor/windows/animation/AnimationSocketPanel.cpp");
        CHECK(sockets.find("if(sockets.empty()){ImGui::TextDisabled(\"Nosocketsdefined\");drawSaveButton(") != std::string::npos);
        CHECK(sockets.find("canSave=!meshPath.empty()&&(!sockets.empty()||!savedSockets.empty());") != std::string::npos);
        const std::string chains = compactSource("editor/windows/animation/AnimationIKChainPanel.cpp");
        CHECK(chains.find("if(chains.empty()){ImGui::TextDisabled(\"NoIKchainsdefined\");drawSaveButton(") != std::string::npos);
        CHECK(chains.find("canSave=!meshPath.empty()&&(!chains.empty()||!savedChains.empty());") != std::string::npos);
        const std::string events = compactSource("editor/windows/animation/AnimationTimelinePanel.cpp");
        checkInOrder(bodyOf(events, "voidAnimationTimelinePanel::drawEventEditor(", "voidAnimationTimelinePanel::drawEventSaveButton("),
                     {"drawEventSaveButton(events,savedEvents,animationPath);", "drawEventList(events);"});
    }

    TEST_CASE("VK-1898: a prefab rig that uses a reimported file is built again from the files")
    {
        const std::string controller = compactSource("graphics/controllers/preview/PrefabRigPreviewController.cpp");
        checkInOrder(bodyOf(controller, "voidPrefabRigPreviewController::onAssetReloaded(", "boolPrefabRigPreviewController::buildPartPipeline("),
                     {"asset::isSameAsset(path,assembly->meshPath(i))", "asset::isSameAsset(path,assembly->animatorPath(i))",
                      "prefabrig::animatorPlaysClip(*data,path)", "reloadRequested=true;"});
        CHECK(bodyOf(controller, "boolPrefabRigPreviewController::updateTransformsFromDesc(", "voidPrefabRigPreviewController::onAssetReloaded(")
                  .find("if(!built||reloadRequested)returnfalse;") != std::string::npos);
        // The rig's own cache would hand the old skeleton and clips back, and so would Animation.dll's until the scene
        // animators' queued reload ran.
        checkInOrder(bodyOf(controller, "boolPrefabRigPreviewController::buildFromDesc(", "boolPrefabRigPreviewController::updateTransformsFromDesc("),
                     {"device.getLogicalDevice().waitIdle();", "if(reloadRequested){reloadRequested=false;",
                      "animation::RuntimeAnimatorSystem::instance().syncWithRegistry();",
                      "unsavedEdits=assembly->authoringEdits();", "assembly.emplace();", "assembly->build(desc);",
                      "assembly->applyAuthoringEdits(unsavedEdits);"});

        const std::string adapter = compactSource("core/adapters/render/PrefabRigPreviewAdapter.cpp");
        checkInOrder(bodyOf(adapter, "PrefabRigPreviewAdapter::PrefabRigPreviewAdapter()", "PrefabRigPreviewAdapter::~PrefabRigPreviewAdapter()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                      "onAssetChanged(notification.type,notification.path);",
                      "subscribe<events::resource::AssetSavedNotification>(",
                      "onAssetChanged(resource::AssetType::Animator,notification.filePath);"});
        checkInOrder(bodyOf(adapter, "PrefabRigPreviewAdapter::~PrefabRigPreviewAdapter()", "PrefabRigPreviewAdapter::getController("),
                     {"{&assetReloadToken,&assetSavedToken}", "unsubscribe(*token);", "controllers.clear();"});
    }

    TEST_CASE("VK-1898: an open prefab window asks its preview after every reimport and every saved file")
    {
        const std::string code = compactSource("editor/windows/preview/PrefabSandboxController.cpp");
        checkInOrder(bodyOf(code, "voidPrefabSandboxController::openSandbox()", "voidPrefabSandboxController::closeSandbox()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(", "transformsDirty=true;",
                      "subscribe<events::resource::AssetSavedNotification>(", "transformsDirty=true;"});
        checkInOrder(bodyOf(code, "voidPrefabSandboxController::closeSandbox()", "voidPrefabSandboxController::rebuildRigFromSandbox()"),
                     {"unsubscribe(assetReloadToken);", "unsubscribe(assetSavedToken);"});
        checkInOrder(bodyOf(code, "voidPrefabSandboxController::syncTransformsFromSandbox()", "voidPrefabSandboxController::initPreviewRenderer()"),
                     {"UpdatePrefabRigPreviewTransformsCommand", "if(!applied)rebuildRigFromSandbox();"});
    }

    TEST_CASE("VK-1898: an open Retargeting window follows its meshes and its source clip")
    {
        const std::string code = compactSource("editor/windows/animation/RetargetingEditorWindow.cpp");
        checkInOrder(bodyOf(code, "RetargetingEditorWindow::RetargetingEditorWindow(", "RetargetingEditorWindow::~RetargetingEditorWindow()"),
                     {"subscribe<events::lifecycle::AssetReloadedNotification>(",
                      "side->meshReimported|=asset::isSameAsset(notification.path,side->meshPath);",
                      "previewOutdated|=asset::isSameAsset(notification.path,sourceAnimPath);"});
        CHECK(bodyOf(code, "RetargetingEditorWindow::~RetargetingEditorWindow()", "voidRetargetingEditorWindow::initPreview()")
                  .find("unsubscribe(assetReloadToken);") != std::string::npos);
        // The bone mapping edited in the window is not mapped from scratch, and a paused preview stays paused.
        checkInOrder(bodyOf(code, "voidRetargetingEditorWindow::followReimports()", "voidRetargetingEditorWindow::drawPreview()"),
                     {"HumanoidRigDatarig=side->rig;", "loadMesh(*side,side->meshPath);", "side->rig=std::move(rig);",
                      "loadedPreviewMeshPath.clear();", "&&animInPreview)applyPreview(false);"});
        checkInOrder(bodyOf(code, "voidRetargetingEditorWindow::draw()", "maximizer.preBegin();"),
                     {"initPreview();", "followReimports();"});
    }

    TEST_CASE("VK-1898: a preview mesh is destroyed only once the GPU is done with it")
    {
        const std::string code = compactSource("graphics/render/mesh/SkinnedMeshPipelineRender.cpp");
        checkInOrder(bodyOf(code, "voidSkinnedMeshPipeline::unloadMesh()", "voidSkinnedMeshPipeline::loadMaterial("),
                     {"if(!loadedMesh)return;", "device.getLogicalDevice().waitIdle();", "destroyMeshGPUBuffers();"});
    }
}
