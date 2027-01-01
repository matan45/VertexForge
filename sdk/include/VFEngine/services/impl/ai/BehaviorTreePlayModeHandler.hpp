#pragma once

#include "../../data/EntityHandle.hpp"
#include "../../data/EditorMode.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../common/PlayArrivals.hpp"
#include <behaviortree/BlackboardInitialValue.hpp>

#include <atomic>
#include <vector>

namespace services
{
    class IBehaviorTreeProvider;

    class BehaviorTreePlayModeHandler
    {
    public:
        explicit BehaviorTreePlayModeHandler(IBehaviorTreeProvider* provider);
        ~BehaviorTreePlayModeHandler();

        BehaviorTreePlayModeHandler(const BehaviorTreePlayModeHandler&) = delete;
        BehaviorTreePlayModeHandler& operator=(const BehaviorTreePlayModeHandler&) = delete;

        void subscribeToEvents();
        void unsubscribeFromEvents();

        // Every frame, before the scripts (one finds the tree of its entity in onStart) and while no tree ticks. Trees
        // start here, not when Play is announced: a world then takes its saved entities out and reads them again.
        void update();

    private:
        void onEditorModeChanged(EditorMode previousMode, EditorMode currentMode);
        void enterPlayMode();
        void exitPlayMode();
        void attachBehaviorTrees(const std::vector<EntityHandle>& entities);
        void retryMissingTargets();

        // A start value whose entity was not found. It may come with its sector.
        struct MissingTarget
        {
            EntityHandle owner;
            behaviortree::BlackboardInitialValue value;
            bool reported = false;
        };

        IBehaviorTreeProvider* provider = nullptr;
        ::events::SubscriptionToken editorModeChangedToken;
        ::events::SubscriptionToken entityDeletedToken;
        ::events::SubscriptionToken sceneClearedToken;
        ::events::SubscriptionToken sectorLoadedToken;
        PlayArrivals arrivals;
        std::atomic<bool> entitiesGone{false};
        std::atomic<bool> sectorLoaded{false};
        std::vector<MissingTarget> missingTargets;
    };
}
