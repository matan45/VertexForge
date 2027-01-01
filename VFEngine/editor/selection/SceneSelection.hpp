#pragma once
#include "data/EntityConversion.hpp"
#include "events/EventDispatcher.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include <vector>

namespace selection
{
    // The whole editor shares one selection, and the UI Layer Builder puts its widgets there too. This is the part that
    // belongs to the scene, in the same order. The Scene Graph panel and the viewport act on nothing else.
    inline std::vector<services::EntityHandle> selectedInScene()
    {
        auto selected = events::EventDispatcher::instance().query(events::scene::GetSelectedEntitiesQuery{});
        const auto& registry = scene::EntityRegistry::getRegistry();
        std::erase_if(selected, [&registry](services::EntityHandle handle)
        {
            return scene::isInEditorSandbox(registry, services::internal::fromHandle(handle));
        });
        return selected;
    }
}
