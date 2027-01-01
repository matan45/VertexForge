#pragma once
#include "../../interfaces/scripting/IScriptingService.hpp"
#include "../../providers/scripting/IScriptingProvider.hpp"
#include "ScriptErrorReporter.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "components/Components.hpp"
#include "scripting/ScriptTickGovernor.hpp"
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace services
{
    class ScriptingServiceImpl : public IScriptingService
    {
    private:
        IScriptingProvider* scriptingProvider;
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;

        struct ScriptUpdateEntry
        {
            entt::entity entity;
            size_t scriptIndex;
            int priority;
        };
        std::vector<ScriptUpdateEntry> cachedUpdateList;
        // Rebuild + sort cachedUpdateList only when the script set changes
        // (attach/detach, entity create/destroy, priority edits) instead of
        // every frame — set by mutators and the ScriptComponent registry hooks
        bool scriptListDirty = true;

        // VK-1536 — reused scratch so the per-script crash breadcrumb costs no heap traffic.
        // std::string keeps its capacity across clear()/assign(), so these allocate once and then
        // never again, instead of building fresh temporaries for every script every frame.
        std::string crashContextScratch;
        std::string entityNameScratch;
        // VK-1835: the script path is copied too before a hook runs, for the same reason as the entity name: the
        // script may destroy its own entity (and the entry holding the path) inside the hook.
        std::string scriptPathScratch;

        // A callback may destroy any entity and detach any script. So a pass over the scripts walks a list like this one
        // and looks each script up again.
        struct StartedScript
        {
            entt::entity entity;
            uint64_t instanceId;
        };
        std::vector<StartedScript> startedScratch;

        // The instances whose entity went away another way than detachScript, until unloadOrphanedInstances.
        std::vector<uint64_t> orphanedInstances;

        // VK-1835: script hook errors, logged once per instance and hook, then only as repeat counts.
        ScriptErrorReporter errorReporter;

        void rebuildScriptUpdateList(entt::registry& registry);

        // VK-1835: points the crash breadcrumb at this hook, runs it, and reports a script error it throws.
        // scriptPath and entityName must be copies that outlive the call. Defined in the .cpp, its only user.
        template<std::invocable Call>
        void invokeScriptHook(ScriptHook hook, uint64_t instanceId, std::string_view scriptPath,
                              std::string_view entityName, Call&& call);

        static void collectStartedScripts(entt::registry& registry, std::vector<StartedScript>& scripts);

        // Runs a hook of every started and enabled script on an active entity.
        template<std::invocable<uint64_t> Call>
        void forEachStartedScript(ScriptHook hook, Call&& call);

        void unloadOrphanedInstances();

        void onScriptComponentChanged(entt::registry& registry, entt::entity entity);
        void onScriptComponentDestroyed(entt::registry& registry, entt::entity entity);

        std::string getManifestPath() const;

    public:
        explicit ScriptingServiceImpl(IScriptingProvider* scriptingProvider,
                                      std::shared_ptr<scene::SceneGraphSystem> sceneGraph);
        ~ScriptingServiceImpl() override;

        void registerEventHandlers() override;

        // === Script Building ===
        ScriptBuildResult buildScripts() override;
        void cleanScripts() override;
        bool isCompiled() const override;

        // === Script Component (Multi-Script Support) ===
        bool attachScript(EntityHandle entity, const ScriptData& data) override;
        void detachScript(EntityHandle entity, const std::string& scriptPath) override;
        std::vector<std::string> getScriptPaths(EntityHandle entity) const override;
        void setScriptEnabled(EntityHandle entity, const std::string& scriptPath, bool enabled) override;
        bool isScriptEnabled(EntityHandle entity, const std::string& scriptPath) const override;

        void updateScripts(float deltaTime) override;
        void fixedUpdateScripts(float fixedDeltaTime) override;
        void lateUpdateScripts(float deltaTime) override;
        void stopAllScripts() override;
    };
}
