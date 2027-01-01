#include <doctest.h>

#include <rendertexture/RenderTextureRequest.hpp>

#include <cctype>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1818: an OnDemand render texture asked for before the scene renderer is ready (the first frames of Play) still
// gets its image, and the debug report names the textures the last frame drew.
namespace
{
    // An engine source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text from `start` to the next `end`; both must exist.
    std::string between(const std::string& code, const std::string& start, const std::string& end)
    {
        const size_t from = code.find(start);
        REQUIRE_MESSAGE(from != std::string::npos, "missing " << start);
        const size_t to = code.find(end, from + start.size());
        REQUIRE_MESSAGE(to != std::string::npos, "missing " << end);
        return code.substr(from, to - from);
    }

    bool contains(const std::string& code, const char* needle)
    {
        return code.find(needle) != std::string::npos;
    }
}

TEST_SUITE("RenderTextureRequest")
{
    using rendertexture::UpdateMode;
    using rendertexture::keepsRenderRequest;

    TEST_CASE("only an on-demand request that drew nothing is kept")
    {
        CHECK(keepsRenderRequest(UpdateMode::OnDemand, false));
        CHECK_FALSE(keepsRenderRequest(UpdateMode::OnDemand, true));
        // These two ask again by themselves.
        CHECK_FALSE(keepsRenderRequest(UpdateMode::EveryFrame, false));
        CHECK_FALSE(keepsRenderRequest(UpdateMode::EveryFrame, true));
        CHECK_FALSE(keepsRenderRequest(UpdateMode::FixedInterval, false));
        CHECK_FALSE(keepsRenderRequest(UpdateMode::FixedInterval, true));
    }

    TEST_CASE("the controller asks again after a render that drew nothing")
    {
        const std::string controller = compactSource("graphics/controllers/RenderTextureController.cpp");
        const std::string render = between(controller, "void*RenderTextureController::render(",
                                           "RenderTextureController::getLatestImageView(");
        const size_t draw = render.find("viewport->render(");
        const size_t keep = render.find("if(rendertexture::keepsRenderRequest(desc.updateMode,"
                                        "viewport->didSubmitLastRender()))renderRequested=true;");
        REQUIRE(draw != std::string::npos);
        REQUIRE(keep != std::string::npos);
        CHECK(draw < keep);

        // By then shouldRenderThisFrame has already taken the request.
        const std::string should = between(controller, "boolRenderTextureController::shouldRenderThisFrame(",
                                           "voidRenderTextureController::resize(");
        CHECK(contains(should, "if(renderRequested){renderRequested=false;returntrue;}returnfalse;"));
    }

    TEST_CASE("a render that draws nothing gives up before any GPU wait, so asking every frame is cheap")
    {
        const std::string viewport = compactSource("graphics/render/RenderTextureViewPort.cpp");
        const std::string render = between(viewport, "RenderTextureViewPort::render(",
                                           "voidRenderTextureViewPort::cleanUp(");
        const size_t reset = render.find("lastRenderSubmitted=false;");
        const size_t wait = render.find("waitForFences(");
        const size_t submitted = render.find("lastRenderSubmitted=true;");
        REQUIRE(reset != std::string::npos);
        REQUIRE(wait != std::string::npos);
        REQUIRE(submitted != std::string::npos);
        CHECK(reset < render.find("return"));
        REQUIRE(wait < submitted);
        CHECK_FALSE(contains(render.substr(wait, submitted - wait), "return"));
    }

    TEST_CASE("VK-1962: a texture that is not drawn asks for no terrain, no mips and no picture")
    {
        const std::string header = compactSource("graphics/controllers/RenderTextureController.hpp");
        CHECK(contains(header, "boolactive=true;boolhasCamera=false;"));
        CHECK(contains(header, "boolisDrawn()const{returnenabled&&active&&hasCamera;}"));

        const std::string controller = compactSource("graphics/controllers/RenderTextureController.cpp");
        // Also the camera that a script hands over, without a camera entity.
        CHECK(contains(between(controller, "voidRenderTextureController::updateCamera(",
                               "void*RenderTextureController::render("),
                       "hasCamera=true;"));
        CHECK(contains(between(controller, "boolRenderTextureController::shouldRenderThisFrame(",
                               "voidRenderTextureController::resize("),
                       "{if(!isDrawn())returnfalse;"));

        const std::string adapter = compactSource("core/adapters/render/RenderTextureAdapter.cpp");
        const std::string renderAll = between(adapter, "voidRenderTextureAdapter::renderAll(",
                                              "voidRenderTextureAdapter::showLatestImages(");
        // The loop that adds the views, and the one that draws, see only what this lets through.
        CHECK(contains(renderAll, "if(ctrl&&ctrl->isDrawn()){drawn.emplace_back(id,ctrl.get());"
                                  "if(ctrl->shouldRenderThisFrame(deltaTime)){toRender.emplace_back(id,ctrl.get());}}"));
        CHECK(contains(renderAll, "for(auto&[id,ctrl]:drawn){mainOffScreen->addOtherView("));
        CHECK(contains(renderAll, "for(auto&[id,ctrl]:toRender){ctrl->render(passHandler);"));
    }

    TEST_CASE("the report names the textures of the last frame only")
    {
        const std::string adapter = compactSource("core/adapters/render/RenderTextureAdapter.cpp");
        const std::string renderAll = between(adapter, "voidRenderTextureAdapter::renderAll(",
                                              "voidRenderTextureAdapter::showLatestImages(");
        const size_t clear = renderAll.find("submittedLastFrame.clear();");
        const size_t draw = renderAll.find("ctrl->render(passHandler);");
        const size_t add = renderAll.find("if(ctrl->didSubmitLastRender()){submittedLastFrame.push_back(id);");
        REQUIRE(clear != std::string::npos);
        REQUIRE(draw != std::string::npos);
        REQUIRE(add != std::string::npos);
        CHECK(clear < draw);
        CHECK(draw < add);

        const size_t report = adapter.find("RenderTextureAdapter::getActiveRenderTextures()const");
        REQUIRE(report != std::string::npos);
        CHECK(adapter.find("info.submittedLastFrame=std::find(submittedLastFrame.begin(),submittedLastFrame.end(),id)"
                           "!=submittedLastFrame.end();", report) != std::string::npos);
    }
}
