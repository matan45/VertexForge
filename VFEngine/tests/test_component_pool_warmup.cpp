#include <doctest.h>

#include <components/Components.hpp>
#include <scene/ComponentPoolAudit.hpp>
#include <scene/ComponentPoolWarmup.hpp>

#include <entt/entt.hpp>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1825: EnTT creates a pool on the first non-const view/get/storage/emplace of a type, which inserts into the
// registry's pool map; two threads doing that at once corrupt the map (the VK-1820 crash). Every engine pool is now
// created on the main thread at startup (scene::warmComponentPools over components::AllEngineComponents, plus the
// registry context variables in components::WarmedContextTypes), and a Debug/Development tripwire
// (scene::ComponentPoolAudit) reports a pool created while frame tasks or the render thread run. These checks keep
// the lists complete as source text, and pin the warm-up and the audit on a private registry.

namespace
{
    namespace fs = std::filesystem;

    // "struct components::TransformComponent" (MSVC's type name) -> "TransformComponent".
    std::string shortTypeName(std::string name)
    {
        if (const auto at = name.rfind("::"); at != std::string::npos)
            return name.substr(at + 2);
        for (const char* prefix : {"struct ", "class "})
        {
            const std::string p = prefix;
            if (name.rfind(p, 0) == 0)
                return name.substr(p.size());
        }
        return name;
    }

    template<typename... Types>
    std::set<std::string> shortNames(entt::type_list<Types...>)
    {
        return {shortTypeName(std::string(entt::type_id<Types>().name()))...};
    }

    fs::path repoRoot()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        return *root;
    }

    bool isSourceFile(const fs::path& path)
    {
        const std::string extension = path.extension().string();
        return extension == ".hpp" || extension == ".h" || extension == ".cpp";
    }

    bool isUnder(const fs::path& path, const fs::path& folder)
    {
        const std::string text = path.lexically_normal().generic_string();
        const std::string prefix = folder.lexically_normal().generic_string() + "/";
        return text.rfind(prefix, 0) == 0;
    }

    bool isIdentifierChar(char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    }

    size_t skipSpace(const std::string& code, size_t at)
    {
        while (at < code.size() && std::isspace(static_cast<unsigned char>(code[at])) != 0)
            ++at;
        return at;
    }

    // Every `struct XComponent {` definition in comment-free code (also with `final` or a base clause). A forward
    // declaration, a pointer use or a function returning the type does not count. Hand-written: std::regex over the
    // whole engine tree is far too slow in a Debug build.
    std::vector<std::string> componentDefinitions(const std::string& code)
    {
        static const std::string keyword = "struct";
        static const std::string suffix = "Component";
        std::vector<std::string> names;
        for (size_t at = code.find(keyword); at != std::string::npos; at = code.find(keyword, at + keyword.size()))
        {
            const size_t afterKeyword = at + keyword.size();
            if ((at > 0 && isIdentifierChar(code[at - 1])) || afterKeyword >= code.size() ||
                std::isspace(static_cast<unsigned char>(code[afterKeyword])) == 0)
                continue;

            size_t p = skipSpace(code, afterKeyword);
            const size_t nameBegin = p;
            while (p < code.size() && isIdentifierChar(code[p]))
                ++p;
            const std::string name = code.substr(nameBegin, p - nameBegin);
            if (name.size() <= suffix.size() ||
                name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
                continue;

            const size_t end = code.find_first_of("{;", p);
            if (end == std::string::npos || code[end] != '{')
                continue;

            // Only `final` and a base clause may stand between the name and the brace.
            size_t q = skipSpace(code, p);
            if (code.compare(q, 5, "final") == 0 && q + 5 <= end && !isIdentifierChar(code[q + 5]))
                q = skipSpace(code, q + 5);
            if (q == end || code[q] == ':')
                names.push_back(name);
        }
        return names;
    }

    std::vector<std::string> componentsDefinedIn(const fs::path& file)
    {
        return componentDefinitions(repo_scan::stripComments(repo_scan::readFile(file)));
    }

    // The types of every `ctx().emplace<T>` / `ctx().insert_or_assign<T>` call in comment-free code.
    std::vector<std::string> contextTypes(const std::string& code)
    {
        static const std::string call = "ctx()";
        std::vector<std::string> types;
        for (size_t at = code.find(call); at != std::string::npos; at = code.find(call, at + call.size()))
        {
            size_t p = skipSpace(code, at + call.size());
            if (p >= code.size() || code[p] != '.')
                continue;
            p = skipSpace(code, p + 1);
            const size_t methodBegin = p;
            while (p < code.size() && isIdentifierChar(code[p]))
                ++p;
            const std::string method = code.substr(methodBegin, p - methodBegin);
            if (method != "emplace" && method != "insert_or_assign")
                continue;
            p = skipSpace(code, p);
            if (p >= code.size() || code[p] != '<')
                continue;
            p = skipSpace(code, p + 1);
            const size_t typeBegin = p;
            while (p < code.size() && (isIdentifierChar(code[p]) || code[p] == ':'))
                ++p;
            const size_t typeEnd = p;
            p = skipSpace(code, p);
            if (p < code.size() && code[p] == '>' && typeEnd > typeBegin)
                types.push_back(code.substr(typeBegin, typeEnd - typeBegin));
        }
        return types;
    }

    size_t poolCount(const entt::registry& registry)
    {
        const auto pools = registry.storage();
        return static_cast<size_t>(std::distance(pools.begin(), pools.end()));
    }
}

TEST_SUITE("ComponentPoolWarmup")
{
    TEST_CASE("AllEngineComponents lists exactly the component structs defined under utilities/components")
    {
        const fs::path folder = repoRoot() / "VFEngine" / "utilities" / "components";
        REQUIRE(fs::is_directory(folder));

        std::set<std::string> defined;
        for (const auto& entry : fs::directory_iterator(folder))
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".hpp")
                continue;
            for (const std::string& name : componentsDefinedIn(entry.path()))
                defined.insert(name);
        }
        REQUIRE_FALSE(defined.empty());

        const std::set<std::string> listed = shortNames(components::AllEngineComponents{});
        CHECK(listed.size() == components::AllEngineComponents::size);

        for (const std::string& name : defined)
        {
            CAPTURE(name);
            CHECK_MESSAGE(listed.count(name) == 1,
                          name << " is defined under utilities/components but missing from components::"
                                  "AllEngineComponents (Components.hpp), so its pool is not created at startup");
        }
        for (const std::string& name : listed)
        {
            CAPTURE(name);
            CHECK_MESSAGE(defined.count(name) == 1, name << " is listed but no longer defined under utilities/components");
        }
    }

    TEST_CASE("no component struct is defined elsewhere in VFEngine (the warm-up list scans one folder)")
    {
        const fs::path root = repoRoot();
        const fs::path engine = root / "VFEngine";
        const fs::path componentsFolder = engine / "utilities" / "components";
        const fs::path testsFolder = engine / "tests";

        std::vector<std::string> strays;
        for (const auto& entry : fs::recursive_directory_iterator(engine))
        {
            if (!entry.is_regular_file() || !isSourceFile(entry.path()))
                continue;
            if (isUnder(entry.path(), componentsFolder) || isUnder(entry.path(), testsFolder))
                continue;
            const std::string raw = repo_scan::readFile(entry.path());
            if (raw.find("Component") == std::string::npos)
                continue;
            for (const std::string& name : componentDefinitions(repo_scan::stripComments(raw)))
                strays.push_back(entry.path().lexically_relative(root).generic_string() + ": " + name);
        }

        std::string listed;
        for (const std::string& stray : strays)
            listed += "\n  " + stray;
        CHECK_MESSAGE(strays.empty(), "component structs defined outside utilities/components:" << listed);
    }

    TEST_CASE("every registry context variable the engine creates is in WarmedContextTypes")
    {
        const fs::path root = repoRoot();
        const fs::path engine = root / "VFEngine";
        const fs::path testsFolder = engine / "tests";
        // The warm-up itself emplaces every warmed type through a template parameter.
        const fs::path warmup = engine / "utilities" / "scene" / "ComponentPoolWarmup.cpp";
        const std::set<std::string> warmed = shortNames(components::WarmedContextTypes{});

        size_t found = 0;
        for (const auto& entry : fs::recursive_directory_iterator(engine))
        {
            if (!entry.is_regular_file() || !isSourceFile(entry.path()) || isUnder(entry.path(), testsFolder))
                continue;
            if (entry.path().lexically_normal() == warmup.lexically_normal())
                continue;
            const std::string raw = repo_scan::readFile(entry.path());
            if (raw.find("ctx()") == std::string::npos)
                continue;
            for (const std::string& rawType : contextTypes(repo_scan::stripComments(raw)))
            {
                ++found;
                const std::string type = shortTypeName(rawType);
                CAPTURE(entry.path().generic_string());
                CHECK_MESSAGE(warmed.count(type) == 1,
                              type << " is created through registry.ctx() but missing from components::"
                                      "WarmedContextTypes");
            }
        }
        CHECK(found > 0);
    }

    TEST_CASE("warmComponentPools creates every engine pool and the context variables; again, it changes nothing")
    {
        entt::registry registry;
        CHECK(poolCount(registry) == 0);

        scene::warmComponentPools(registry);
        CHECK(poolCount(registry) == components::AllEngineComponents::size);
        CHECK(registry.storage(entt::type_id<components::TransformComponent>().hash()) != nullptr);
        CHECK(registry.storage(entt::type_id<components::PreviewSandboxTagComponent>().hash()) != nullptr);
        CHECK(registry.ctx().contains<components::UIModalState>());
        CHECK(registry.ctx().contains<components::UITooltipState>());
        CHECK(registry.ctx().contains<components::UIPointerState>());

        registry.ctx().get<components::UIPointerState>().overUI = true;
        scene::warmComponentPools(registry);
        CHECK(poolCount(registry) == components::AllEngineComponents::size);
        CHECK(registry.ctx().get<components::UIPointerState>().overUI); // an existing value is kept
    }

    TEST_CASE("the tripwire is armed after the stages and checked right after beginFrame(); both bootstraps warm up")
    {
        const fs::path root = repoRoot();
        const auto compact = [&root](const char* relative) {
            const fs::path path = root / relative;
            REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
            std::string code = repo_scan::stripComments(repo_scan::readFile(path));
            std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
            return code;
        };

        const std::string graph = compact("VFEngine/services/impl/threading/FrameTaskGraph.cpp");
        CHECK(graph.find("scene::poolAudit::armBeforeFrameTasks();graph->execute(profilingEnabled);") !=
              std::string::npos);

        const std::string loop = compact("VFEngine/core/core/MainLoop.cpp");
        CHECK(loop.find("renderController->beginFrame();scene::poolAudit::reportPoolsCreatedSinceArm();") !=
              std::string::npos);

        for (const char* file : {"VFEngine/core/bootstrap/editor/EditorBootstrapInit.cpp",
                                 "VFEngine/core/bootstrap/runtime/RuntimeBootstrapInit.cpp"})
        {
            CAPTURE(file);
            CHECK(compact(file).find("scene::EntityRegistry::init();scene::warmComponentPools(scene::EntityRegistry::"
                                     "getRegistry());") != std::string::npos);
        }

        const std::string plugin = compact("VFEngine/plugin/core/PluginContextImpl.cpp");
        CHECK(plugin.find("if(bridge.findAll){(void)bridge.findAll(scene::EntityRegistry::getRegistry());}") !=
              std::string::npos);
    }

    TEST_CASE("ComponentPoolAudit reports each pool created after arm() once, and reading creates nothing")
    {
        entt::registry registry;
        scene::ComponentPoolAudit audit;
        CHECK_FALSE(audit.isArmed());

        registry.storage<components::NameComponent>();
        audit.arm(registry);
        CHECK(audit.isArmed());
        CHECK(audit.collectNew(registry).empty()); // existed at arm()

        registry.storage<components::TransformComponent>();
        const size_t before = poolCount(registry);
        const std::vector<std::string> created = audit.collectNew(registry);
        CHECK(poolCount(registry) == before);
        REQUIRE(created.size() == 1);
        CHECK(shortTypeName(created[0]) == "TransformComponent");

        CHECK(audit.collectNew(registry).empty()); // reported once

        registry.storage<components::UUIDComponent>();
        audit.arm(registry); // accepted at the next arm()
        CHECK(audit.collectNew(registry).empty());
    }
}
