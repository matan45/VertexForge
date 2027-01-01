#include "print/Log.hpp"
#include "VFXSequencePlayModeHandler.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/project/SceneEvents.hpp"
#include "../../events/animation/AnimationEventEvents.hpp"
#include "../../events/vfx/VFXSequenceRuntimeEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include "components/Components.hpp"
#include <glm/glm.hpp>
#include <algorithm>

namespace services
{
    VFXSequencePlayModeHandler::VFXSequencePlayModeHandler()
        : arrivals([](const entt::registry& registry, entt::entity entity)
                   { return registry.all_of<components::VFXSequenceComponent>(entity); })
    {
    }

    VFXSequencePlayModeHandler::~VFXSequencePlayModeHandler()
    {
        unsubscribeFromEvents();
    }

    void VFXSequencePlayModeHandler::subscribeToEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        editorModeChangedToken = dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& n)
            {
                onEditorModeChanged(n.previousMode, n.currentMode);
            });

        transformChangedToken = dispatcher.subscribe<::events::scene::TransformChangedNotification>(
            [this](const ::events::scene::TransformChangedNotification& n)
            {
                if (sequenceActive.load())
                    onTransformChanged(n.entity);
            });

        // Published on the main thread after the VFX task (VK-1829): only touch the mutex-guarded queue here.
        animationEventToken = dispatcher.subscribe<::events::animation::AnimationEventFiredNotification>(
            [this](const ::events::animation::AnimationEventFiredNotification& n)
            {
                if (sequenceActive.load())
                    onAnimationEvent(n.entity, n.eventName);
            });

        // VK-1438: destroy the auto-played combo when its entity is deleted during Play.
        // EntityDeletedNotification fires per-entity for the whole subtree before removal.
        entityDeletedToken = dispatcher.subscribe<::events::scene::EntityDeletedNotification>(
            [this](const ::events::scene::EntityDeletedNotification& n)
            {
                if (sequenceActive.load())
                    onEntityDeleted(n.entity);
            });

        sceneClearedToken = dispatcher.subscribe<::events::scene::SceneClearedNotification>(
            [this](const ::events::scene::SceneClearedNotification&)
            {
                if (sequenceActive.load())
                    destroyCombos();
            });

        arrivals.subscribe();
    }

    void VFXSequencePlayModeHandler::unsubscribeFromEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (editorModeChangedToken.isValid()) { dispatcher.unsubscribe(editorModeChangedToken); editorModeChangedToken = {}; }
        if (transformChangedToken.isValid()) { dispatcher.unsubscribe(transformChangedToken); transformChangedToken = {}; }
        if (animationEventToken.isValid()) { dispatcher.unsubscribe(animationEventToken); animationEventToken = {}; }
        if (entityDeletedToken.isValid()) { dispatcher.unsubscribe(entityDeletedToken); entityDeletedToken = {}; }
        if (sceneClearedToken.isValid()) { dispatcher.unsubscribe(sceneClearedToken); sceneClearedToken = {}; }
        arrivals.unsubscribe();
    }

    void VFXSequencePlayModeHandler::onEditorModeChanged(EditorMode previousMode, EditorMode currentMode)
    {
        if (previousMode == EditorMode::Edit && currentMode == EditorMode::Play)
            enterPlayMode();
        else if (previousMode == EditorMode::Play && currentMode == EditorMode::Edit)
            exitPlayMode();
    }

    void VFXSequencePlayModeHandler::onAnimationEvent(EntityHandle entity, const std::string& eventName)
    {
        std::lock_guard<std::mutex> lock(pendingMutex);
        if (pendingTriggers.size() >= MAX_PENDING_TRIGGERS)
            return; // drop under flood rather than grow unbounded
        pendingTriggers.push_back(PendingTrigger{entity, eventName});
    }

    void VFXSequencePlayModeHandler::onTransformChanged(EntityHandle entity)
    {
        VFXComboInstanceId comboId = 0;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            auto it = autoPlayCombos.find(entity);
            if (it == autoPlayCombos.end())
                return;
            comboId = it->second;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = internal::fromHandle(entity);
        if (!registry.valid(enttEntity) || !registry.all_of<components::WorldTransformComponent>(enttEntity))
            return;

        const auto& worldTransform = registry.get<components::WorldTransformComponent>(enttEntity);

        events::vfxsequence::SetVFXComboInstanceTransformCommand cmd;
        cmd.comboId = comboId;
        cmd.worldTransform = worldTransform.worldMatrix;
        ::events::EventDispatcher::instance().execute(cmd);
    }

    void VFXSequencePlayModeHandler::drainPendingTriggers()
    {
        std::vector<PendingTrigger> triggers;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            if (pendingTriggers.empty())
                return;
            triggers.swap(pendingTriggers);
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        for (const auto& trigger : triggers)
        {
            auto enttEntity = internal::fromHandle(trigger.entity);
            if (!registry.valid(enttEntity) || !registry.all_of<components::VFXSequenceComponent>(enttEntity))
                continue;

            const auto& comp = registry.get<components::VFXSequenceComponent>(enttEntity);

            glm::mat4 worldMatrix{1.0f};
            if (registry.all_of<components::WorldTransformComponent>(enttEntity))
                worldMatrix = registry.get<components::WorldTransformComponent>(enttEntity).worldMatrix;

            for (const auto& mapping : comp.triggers)
            {
                if (mapping.eventName != trigger.eventName || !mapping.sequenceRef.isValid())
                    continue;

                events::vfxsequence::CreateVFXComboInstanceCommand createCmd;
                createCmd.sequenceAssetPath = mapping.sequenceRef.resolve();
                createCmd.worldTransform = worldMatrix;
                createCmd.entityId = static_cast<uint32_t>(enttEntity);
                createCmd.autoDestroyOnFinish = true;
                const VFXComboInstanceId comboId = dispatcher.execute(createCmd);
                if (comboId == 0)
                    continue;

                events::vfxsequence::PlayVFXComboInstanceCommand playCmd;
                playCmd.comboId = comboId;
                dispatcher.execute(playCmd);

                if (!mapping.socketName.empty())
                {
                    events::vfxsequence::AttachVFXComboInstanceToSocketCommand attachCmd;
                    attachCmd.comboId = comboId;
                    attachCmd.entityHandle = trigger.entity.id;
                    attachCmd.socketName = mapping.socketName;
                    dispatcher.execute(attachCmd);
                }

                {
                    std::lock_guard<std::mutex> lock(pendingMutex);
                    triggeredCombos.push_back(comboId);
                }
            }
        }
    }

    void VFXSequencePlayModeHandler::tryAutoPlayCombo(EntityHandle handle)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        entt::entity entity = internal::fromHandle(handle);
        const auto& comp = registry.get<components::VFXSequenceComponent>(entity);
        const bool autoPlay = comp.autoPlay;
        const bool loop = comp.loop;
        const std::string sequencePath = comp.sequenceRef.isValid() ? comp.sequenceRef.resolve() : std::string{};
        const std::string socketName = comp.socketName;

        if (!autoPlay || sequencePath.empty())
            return;

        auto& dispatcher = ::events::EventDispatcher::instance();

        events::vfxsequence::CreateVFXComboInstanceCommand createCmd;
        createCmd.sequenceAssetPath = sequencePath;
        // An entity of this frame has no WorldTransformComponent yet.
        createCmd.worldTransform = scene::composeWorldMatrix(registry, entity);
        createCmd.entityId = static_cast<uint32_t>(entity);
        createCmd.autoDestroyOnFinish = !loop; // looping standalone combos persist until exit-play
        createCmd.loopSequence = loop;         // VK-1498 — and replay the whole schedule each cycle
        const VFXComboInstanceId comboId = dispatcher.execute(createCmd);
        if (comboId == 0)
            return;

        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            autoPlayCombos.emplace(handle, comboId);
        }

        if (registry.valid(entity) && registry.all_of<components::VFXSequenceComponent>(entity))
            registry.get<components::VFXSequenceComponent>(entity).runtimeComboId = comboId;

        events::vfxsequence::PlayVFXComboInstanceCommand playCmd;
        playCmd.comboId = comboId;
        dispatcher.execute(playCmd);

        if (!socketName.empty())
        {
            events::vfxsequence::AttachVFXComboInstanceToSocketCommand attachCmd;
            attachCmd.comboId = comboId;
            attachCmd.entityHandle = handle.id;
            attachCmd.socketName = socketName;
            dispatcher.execute(attachCmd);
        }
    }

    void VFXSequencePlayModeHandler::enterPlayMode()
    {
        arrivals.begin();
        sequenceActive = true;
        vfLogInfo("VFX sequence play mode started");
    }

    void VFXSequencePlayModeHandler::onEntityDeleted(EntityHandle entity)
    {
        VFXComboInstanceId comboId = 0;

        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            auto it = autoPlayCombos.find(entity);
            if (it != autoPlayCombos.end())
            {
                comboId = it->second;
                autoPlayCombos.erase(it);
            }
        }

        if (comboId != 0)
        {
            events::vfxsequence::DestroyVFXComboInstanceCommand cmd;
            cmd.comboId = comboId;
            ::events::EventDispatcher::instance().execute(cmd);
        }
    }

    void VFXSequencePlayModeHandler::autoPlayArrivals()
    {
        for (const EntityHandle handle : arrivals.take())
            tryAutoPlayCombo(handle);
    }

    void VFXSequencePlayModeHandler::exitPlayMode()
    {
        sequenceActive = false;
        arrivals.end();
        destroyCombos();

        vfLogInfo("VFX sequence play mode stopped");
    }

    void VFXSequencePlayModeHandler::destroyCombos()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        auto destroy = [&dispatcher](VFXComboInstanceId comboId)
        {
            events::vfxsequence::DestroyVFXComboInstanceCommand cmd;
            cmd.comboId = comboId;
            dispatcher.execute(cmd);
        };

        std::unordered_map<EntityHandle, VFXComboInstanceId, EntityHandle::Hash> autoCombos;
        std::vector<VFXComboInstanceId> triggerCombos;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            autoCombos.swap(autoPlayCombos);
            triggerCombos.swap(triggeredCombos);
            pendingTriggers.clear();
        }

        for (const auto& [handle, comboId] : autoCombos)
        {
            destroy(comboId);
            auto enttEntity = internal::fromHandle(handle);
            if (registry.valid(enttEntity) && registry.all_of<components::VFXSequenceComponent>(enttEntity))
                registry.get<components::VFXSequenceComponent>(enttEntity).runtimeComboId = 0;
        }
        for (VFXComboInstanceId comboId : triggerCombos)
            destroy(comboId);
    }

    void VFXSequencePlayModeHandler::update(float deltaTime)
    {
        if (!sequenceActive.load())
            return;

        autoPlayArrivals();
        drainPendingTriggers();

        auto& dispatcher = ::events::EventDispatcher::instance();
        events::vfxsequence::UpdateVFXSequenceRuntimeCommand cmd;
        cmd.deltaTime = deltaTime;
        dispatcher.execute(cmd);

        std::vector<VFXComboInstanceId> triggerSnapshot;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            triggerSnapshot = triggeredCombos;
        }

        // Drop ids of triggered combos that have finished/auto-destroyed, so the list does
        // not grow across a long play session (they were only tracked for exit-play teardown).
        if (!triggerSnapshot.empty())
        {
            std::vector<VFXComboInstanceId> finished;
            for (VFXComboInstanceId id : triggerSnapshot)
            {
                events::vfxsequence::IsVFXComboInstancePlayingQuery q;
                q.comboId = id;
                if (!dispatcher.query(q))
                    finished.push_back(id);
            }

            if (!finished.empty())
            {
                std::lock_guard<std::mutex> lock(pendingMutex);
                triggeredCombos.erase(
                    std::remove_if(triggeredCombos.begin(), triggeredCombos.end(),
                        [&finished](VFXComboInstanceId id)
                        {
                            return std::find(finished.begin(), finished.end(), id) != finished.end();
                        }),
                    triggeredCombos.end());
            }
        }
    }
}
