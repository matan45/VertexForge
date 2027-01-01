#pragma once

#include "../data/EntityConversion.hpp"
#include "../data/EntityHandle.hpp"
#include "../events/EventDispatcher.hpp"
#include "../events/audio/AudioSnapshotEvents.hpp"
#include "../events/scripting/ScriptingEvents.hpp"
#include "components/Components.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"

#include <string>
#include <utility>
#include <vector>

namespace services::internal
{
    inline void collectSubtreeHandles(const scene::Entity& entity, std::vector<EntityHandle>& out)
    {
        out.push_back(toHandle(entity.getHandle()));
        for (const auto& child : entity.getChildren())
            collectSubtreeHandles(child, out);
    }

    inline std::vector<EntityHandle> collectSubtreeHandles(const scene::Entity& root)
    {
        std::vector<EntityHandle> handles;
        collectSubtreeHandles(root, handles);
        return handles;
    }

    // Call it first when entities go, while they are whole: onDestroy runs, and it may destroy any of them itself.
    // True when a script was ended: then the scene may look different now.
    inline bool detachScripts(const std::vector<EntityHandle>& entities)
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (!dispatcher.hasCommandHandler<events::scripting::DetachScriptCommand>())
            return false;

        bool ended = false;
        const auto& registry = scene::EntityRegistry::getRegistry();
        for (const EntityHandle handle : entities)
        {
            const entt::entity entity = fromHandle(handle);
            if (!registry.valid(entity) || !registry.all_of<components::ScriptComponent>(entity))
                continue;

            // Copied: each detach takes its entry out of the list, the last one the component as well.
            std::vector<std::string> scriptPaths;
            for (const auto& entry : registry.get<components::ScriptComponent>(entity).scripts)
            {
                if (entry.instanceId != 0) // else nothing of it runs, e.g. in Edit mode
                    scriptPaths.push_back(entry.scriptPath);
            }

            for (const std::string& scriptPath : scriptPaths)
            {
                if (!registry.valid(entity))
                    break;
                events::scripting::DetachScriptCommand command;
                command.entity = handle;
                command.scriptPath = scriptPath;
                dispatcher.execute(command);
                ended = true;
            }
        }
        return ended;
    }

    // With Loops, the other sounds are heard to their end: an explosion may be the last thing its object does.
    enum class SoundsToEnd { All, Loops };

    // Call it while the entities are there: only the component knows its sound, which plays on without it.
    inline void endSounds(const std::vector<EntityHandle>& entities, SoundsToEnd which = SoundsToEnd::All)
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (!dispatcher.hasCommandHandler<::events::audio::snapshot::FadeOutAudioCommand>())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        const auto end = [&dispatcher, which](auto* source)
        {
            if (!source || source->activeHandle == 0 || (which == SoundsToEnd::Loops && !source->loop))
                return;

            ::events::audio::snapshot::FadeOutAudioCommand fade;
            fade.handleId = std::exchange(source->activeHandle, 0);
            fade.fadeDurationMs = 300.0f;
            source->isPlaying = false;
            dispatcher.execute(fade);
        };
        for (const EntityHandle handle : entities)
        {
            const entt::entity entity = fromHandle(handle);
            if (!registry.valid(entity))
                continue;
            end(registry.try_get<components::AudioSource2DComponent>(entity));
            end(registry.try_get<components::AudioSource3DComponent>(entity));
        }
    }
}
