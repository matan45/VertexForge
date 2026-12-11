// VK-1807: the terrain draw ran, but its TASK stage read nothing from the terrain-data descriptor set while
// that set was bound at set 11 (NVIDIA 621.24): tiles.length() was 0 and stores to the stats buffer were
// lost, so nothing was emitted. The mesh and fragment stages read the same set at set 11 fine, and the
// terrain shadow pipeline's task stage read the very same vk::DescriptorSet bound at set 0. The set moved
// to set 1. Sets 0..4 are what every task stage that works on the GPU uses; this suite keeps every task
// stage (and every file it includes) inside that range, and pins both sides of the terrain-data move.
#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <string>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    // The highest descriptor set index a task stage may declare: the range known to work (VK-1807).
    constexpr int kHighestTaskStageSet = 4;

    fs::path repoRoot()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        return *root;
    }

    std::vector<std::string> splitLines(const std::string& text)
    {
        std::vector<std::string> lines;
        std::string line;
        for (const char c : text)
        {
            if (c == '\n')
            {
                lines.push_back(line);
                line.clear();
            }
            else if (c != '\r')
            {
                line += c;
            }
        }
        lines.push_back(line);
        return lines;
    }

    // The text of every `#type TASK` section of an engine shader file, up to the next `#type` line
    // (core::Shader splits a file into stages the same way).
    std::vector<std::string> taskSections(const std::string& source)
    {
        std::vector<std::string> sections;
        std::string current;
        bool inTask = false;
        for (const std::string& line : splitLines(source))
        {
            if (line.rfind("#type ", 0) == 0)
            {
                if (inTask)
                    sections.push_back(current);
                current.clear();
                std::string stage = line.substr(6);
                while (!stage.empty() && (stage.back() == ' ' || stage.back() == '\t'))
                    stage.pop_back();
                std::transform(stage.begin(), stage.end(), stage.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                inTask = stage == "TASK";
                continue;
            }
            if (inTask)
            {
                current += line;
                current += '\n';
            }
        }
        if (inTask)
            sections.push_back(current);
        return sections;
    }

    struct SetDeclaration
    {
        std::string where;
        std::string value;
    };

    // Every `set = <value>` inside a `layout(...)` of `code` and, recursively, of the files it #includes
    // (resolved against `folder`, as the engine's ShaderIncluder does). Comments are ignored; #ifdef blocks
    // are not, so a declaration counts whatever macros a permutation defines.
    void collectSetDeclarations(const std::string& code, const fs::path& folder, const std::string& where,
                                std::vector<SetDeclaration>& out, std::vector<fs::path>& visited)
    {
        const std::string stripped = repo_scan::stripComments(code);

        static const std::regex layoutPattern(R"(layout\s*\(([^)]*)\))");
        static const std::regex setPattern(R"(\bset\s*=\s*([A-Za-z0-9_]+))");
        for (auto it = std::sregex_iterator(stripped.begin(), stripped.end(), layoutPattern);
             it != std::sregex_iterator(); ++it)
        {
            const std::string qualifiers = (*it)[1].str();
            std::smatch match;
            if (std::regex_search(qualifiers, match, setPattern))
                out.push_back({where, match[1].str()});
        }

        static const std::regex includePattern(R"re(#\s*include\s*"([^"]+)")re");
        for (auto it = std::sregex_iterator(stripped.begin(), stripped.end(), includePattern);
             it != std::sregex_iterator(); ++it)
        {
            const fs::path target = fs::weakly_canonical(folder / (*it)[1].str());
            if (std::find(visited.begin(), visited.end(), target) != visited.end())
                continue;
            visited.push_back(target);
            REQUIRE_MESSAGE(fs::exists(target), where << " includes a missing file: " << target.string());
            collectSetDeclarations(repo_scan::readFile(target), target.parent_path(),
                                   target.filename().string() + " (included by " + where + ")", out, visited);
        }
    }

    bool isNumber(const std::string& text)
    {
        return !text.empty() &&
               std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    }

    std::string codeOf(const fs::path& path)
    {
        const std::string text = repo_scan::readFile(path);
        REQUIRE_MESSAGE(!text.empty(), "could not read " << path.string());
        return repo_scan::stripComments(text);
    }
}

TEST_CASE("task shader set indices: every task stage declares descriptor sets 0..4 only")
{
    const fs::path shaders = repoRoot() / "resources" / "shaders";
    REQUIRE(fs::is_directory(shaders));

    size_t taskStages = 0;
    size_t declarations = 0;
    for (const auto& entry : fs::recursive_directory_iterator(shaders))
    {
        if (!entry.is_regular_file() || entry.path().extension() != ".glsl")
            continue;

        const std::string relative = fs::relative(entry.path(), shaders).generic_string();
        for (const std::string& section : taskSections(repo_scan::readFile(entry.path())))
        {
            ++taskStages;
            std::vector<SetDeclaration> found;
            std::vector<fs::path> visited;
            collectSetDeclarations(section, entry.path().parent_path(), relative, found, visited);

            for (const SetDeclaration& declaration : found)
            {
                ++declarations;
                CAPTURE(declaration.where);
                CAPTURE(declaration.value);
                // A macro set index cannot be checked here; task stages have always used literals.
                REQUIRE_MESSAGE(isNumber(declaration.value),
                                "a task stage declares a non-literal set index: " << declaration.value);
                CHECK_MESSAGE(std::stoi(declaration.value) <= kHighestTaskStageSet,
                              declaration.where << " declares set " << declaration.value
                                                << " in a TASK stage; task stages read sets 0.."
                                                << kHighestTaskStageSet << " only (VK-1807)");
            }
        }
    }

    // Eight task stages today (scene, terrain, billboard, grass, two depth prepasses, two shadow passes):
    // a scan that found none would prove nothing.
    CHECK(taskStages >= 8);
    CHECK(declarations >= taskStages);
}

TEST_CASE("task shader set indices: the terrain-data set is set 1 in the shaders and in the C++ layouts")
{
    const fs::path root = repoRoot();
    const fs::path shaders = root / "resources" / "shaders";

    const std::string task = codeOf(shaders / "gpudriven" / "task_terrain.glsl");
    CHECK(task.find("layout(std430, set = 1, binding = 0) readonly buffer TerrainTileBuffer") != std::string::npos);
    CHECK(task.find("layout(std430, set = 1, binding = 1) buffer TerrainStatsBuffer") != std::string::npos);

    // The mesh and fragment stages share the set, so both declare the tile buffer at set 1; the
    // fragment-only weight-map set took set 11.
    const std::string mesh = codeOf(shaders / "gpudriven" / "mesh_terrain.glsl");
    const std::string meshTiles = "layout(std430, set = 1, binding = 0) readonly buffer TerrainTileBuffer";
    const size_t firstTiles = mesh.find(meshTiles);
    REQUIRE(firstTiles != std::string::npos);
    CHECK(mesh.find(meshTiles, firstTiles + 1) != std::string::npos);
    CHECK(mesh.find("layout(std430, set = 11, binding = 0) readonly buffer WeightMapBuffer") != std::string::npos);

    const std::string prepassTask = codeOf(shaders / "depthprepass" / "task_terrain_depth_prepass.glsl");
    const std::string prepassMesh = codeOf(shaders / "depthprepass" / "mesh_terrain_depth_prepass.glsl");
    CHECK(prepassTask.find("layout(std430, set = 1, binding = 0) readonly buffer TerrainTileBuffer") != std::string::npos);
    CHECK(prepassMesh.find("layout(std430, set = 1, binding = 0) readonly buffer TerrainTileBuffer") != std::string::npos);

    // The C++ side of the same layouts: the main pass pipeline layout and its bind order, and the depth
    // prepass terrain layout and its bind. A shader and a layout that disagree compile and validate quietly
    // when the types happen to match, so both sides are pinned.
    const fs::path graphics = root / "VFEngine" / "graphics" / "render";
    const std::string pipeline = codeOf(graphics / "gpudriven" / "terrain" / "TerrainMeshShaderPipeline.cpp");
    CHECK(pipeline.find("iblLayout, terrainDataLayout, bindlessTextureLayout, meshletDataLayout,") != std::string::npos);
    CHECK(pipeline.find("cullingOutputLayout, shadowDataLayout, shadowTextureLayout, weightMapLayout") != std::string::npos);

    const std::string dispatch = codeOf(graphics / "gpudriven" / "terrain" / "TerrainMeshShaderPipelineDispatch.cpp");
    CHECK(dispatch.find("iblDescriptorSet, terrainDataDescriptorSet, bindlessDescriptorSet,") != std::string::npos);
    CHECK(dispatch.find("shadowDataDescriptorSet, shadowTextureDescriptorSet, weightMapDescriptorSet") != std::string::npos);

    const std::string prepassLayout = codeOf(graphics / "occlusion" / "DepthPrepassPipeline.cpp");
    CHECK(prepassLayout.find("layouts[1] = info.terrainDataLayout;") != std::string::npos);

    const std::string prepassBind = codeOf(graphics / "gpudriven" / "GPUDrivenRendererDepthPrepass.cpp");
    CHECK(prepassBind.find("1, tileDataDescSet, {});") != std::string::npos);
}
