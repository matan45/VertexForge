#include <doctest.h>

#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimatorStateMachine.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <controllers/AnimatorSystemController.hpp>
#include <events/EventDispatcher.hpp>
#include <events/animation/AnimationEventEvents.hpp>
#include <animator/AnimatorTypes.hpp>
#include <animator/AnimationEventTypes.hpp>
#include <asset/AssetRef.hpp>
#include <asset/AssetGUID.hpp>
#include <resource/Types.hpp>

#include <entt/entt.hpp>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1829: RuntimeAnimatorSystem published AnimationEventFiredNotification from Animation.dll, on the DLL's private
// EventDispatcher copy, so script onAnimationEvent, Animator::pollEvent and VFX combo triggers never heard an event.
// The DLL now copies each fired event into a main-thread outbox, and AnimatorSystemController (Graphics, EXE side)
// publishes the batch on the EXE dispatcher in prepareMeshes, after the socket update. Delivering the events exposed
// stale ones: a paused machine and a weighted-out layer kept last frame's list, so they now report nothing, and only
// the stacks that advanced this frame queue events: instance-group leaders, and since VK-1838 their followers, which
// advance without a pose. The state machines are built as in test_animator_clip_events.cpp; the host wiring needs
// Vulkan, so it is pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // One-bone skeleton with bind and inverse bind poses (AnimationEvaluator::loadAnimation needs both).
    resource::SkeletonData makeSkeleton()
    {
        resource::SkeletonData s;
        s.bones.resize(1);
        s.bindPoses.resize(1);
        s.inverseBindPoses.resize(1);

        s.bones[0].name = "Root";
        s.bones[0].parentIndex = -1;
        s.bones[0].offsetMatrix = glm::mat4(1.0f);
        s.bones[0].preTransform = glm::mat4(1.0f);
        s.bindPoses[0] = glm::mat4(1.0f);
        s.inverseBindPoses[0] = glm::mat4(1.0f);
        s.globalInverseTransform = glm::mat4(1.0f);
        return s;
    }

    // A 1.0 s clip (24 ticks at 24 ticks/s) without timeline events: the tests author their events on the states.
    resource::AnimationData makeClip()
    {
        resource::AnimationData clip;
        clip.name = "clip";
        clip.duration = 24.0f;
        clip.ticksPerSecond = 24.0f;

        resource::BoneAnimation root;
        root.boneName = "Root";
        root.positionKeys = {{0.0f, glm::vec3(0.0f)}, {24.0f, glm::vec3(0.0f)}};
        clip.channels.push_back(root);
        return clip;
    }

    // The load callback ignores the (unresolvable) path and returns the in-memory clip.
    animation::AnimationLoadCallback loaderFor(const resource::AnimationData& clip)
    {
        return [&clip](const std::string&) -> const resource::AnimationData* { return &clip; };
    }

    // A one-state looping graph whose state carries `events`.
    animator::AnimatorGraph makeGraph(const std::string& stateName, std::vector<animator::AnimationEvent> events)
    {
        animator::AnimatorGraph graph;
        animator::AnimatorState state;
        state.id = 1;
        state.name = stateName;
        state.animationRef = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0xB1ull));
        state.loop = true;
        state.events = std::move(events);
        graph.states.push_back(std::move(state));
        graph.defaultStateId = 1;
        graph.nextStateId = 2;
        return graph;
    }

    // Base layer (state "Idle") and an Override overlay layer (state "Wave"), both weight 1.
    animator::AnimatorData makeTwoLayerData(std::vector<animator::AnimationEvent> baseEvents,
                                            std::vector<animator::AnimationEvent> overlayEvents)
    {
        animator::AnimatorData data;
        data.name = "layered";

        animator::AnimationLayerData base;
        base.name = "Base Layer";
        base.graph = makeGraph("Idle", std::move(baseEvents));
        data.layers.push_back(std::move(base));

        animator::AnimationLayerData overlay;
        overlay.name = "Overlay";
        overlay.graph = makeGraph("Wave", std::move(overlayEvents));
        data.layers.push_back(std::move(overlay));
        return data;
    }

    using LayerEventList = std::vector<std::pair<std::string, uint32_t>>;

    // Advances in 0.1 s frames until an update reports events; false when none did within maxFrames.
    bool advanceUntilFired(animation::AnimationLayerStack& stack, int maxFrames)
    {
        for (int i = 0; i < maxFrames; ++i)
        {
            stack.update(0.1f);
            if (!stack.getFiredEvents().empty())
                return true;
        }
        return false;
    }

    LayerEventList firedNow(const animation::AnimationLayerStack& stack)
    {
        LayerEventList out;
        for (const animation::FiredLayerEvent& fired : stack.getFiredEvents())
        {
            CHECK(fired.event != nullptr);
            if (fired.event)
                out.emplace_back(fired.event->name, fired.layerIndex);
        }
        return out;
    }

    // Every event the stack reports over `frames` updates of 0.1 s.
    LayerEventList collect(animation::AnimationLayerStack& stack, int frames)
    {
        LayerEventList all;
        for (int i = 0; i < frames; ++i)
        {
            stack.update(0.1f);
            for (auto& entry : firedNow(stack))
                all.push_back(std::move(entry));
        }
        return all;
    }

    int countEvent(const LayerEventList& events, const std::string& name, uint32_t layerIndex)
    {
        return static_cast<int>(std::count(events.begin(), events.end(), std::make_pair(name, layerIndex)));
    }

    bool anyFromLayer(const LayerEventList& events, uint32_t layerIndex)
    {
        return std::any_of(events.begin(), events.end(),
                           [layerIndex](const auto& entry) { return entry.second == layerIndex; });
    }

    // RuntimeAnimatorSystem::instance() is Animation.dll's process singleton: start and leave its outbox empty.
    struct OutboxDrain
    {
        OutboxDrain() { discard(); }
        ~OutboxDrain() { discard(); }
        OutboxDrain(const OutboxDrain&) = delete;
        OutboxDrain& operator=(const OutboxDrain&) = delete;

        static void discard()
        {
            static_cast<void>(animation::RuntimeAnimatorSystem::instance().takeFiredAnimationEvents());
        }
    };

    struct ReceivedEvent
    {
        uint64_t entityId = 0;
        std::string eventName;
        std::string stateName;
        std::string payload;
    };

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::size_t countOf(const std::string& code, const std::string& needle)
    {
        std::size_t count = 0;
        for (std::size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size()))
            ++count;
        return count;
    }
}

TEST_SUITE("AnimationEventDelivery")
{
    TEST_CASE("a paused state machine reports no events after update")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeClip();
        const auto graph = makeGraph("Idle", {{"Footstep", 0.25f, ""}});

        animation::AnimatorStateMachine sm;
        sm.initializeFromGraph(graph, &skeleton, loaderFor(clip));
        REQUIRE(sm.isInitialized());

        bool fired = false;
        for (int i = 0; i < 5 && !fired; ++i)
        {
            sm.update(0.1f);
            fired = !sm.getFiredEvents().empty();
        }
        REQUIRE(fired);

        // Before VK-1829 the paused update returned early and kept the crossing's list.
        sm.pause();
        sm.update(0.1f);
        CHECK(sm.getFiredEvents().empty());
    }

    TEST_CASE("a weighted-out layer reports no events, not the ones of the frame it last ran")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeClip();
        const auto data = makeTwoLayerData({{"BaseStep", 0.45f, ""}}, {{"Footstep", 0.25f, ""}});

        animation::AnimationLayerStack stack;
        stack.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(stack.isInitialized());
        REQUIRE(stack.getLayerCount() == 2u);

        // The overlay crosses 0.25 first; its event is tagged with the overlay's index.
        REQUIRE(advanceUntilFired(stack, 5));
        const LayerEventList first = firedNow(stack);
        REQUIRE(first.size() == 1u);
        CHECK(countEvent(first, "Footstep", 1) == 1);

        // A weighted-out layer is skipped by update(): its machine still holds "Footstep", which must not come back.
        stack.setLayerWeight(1, 0.0f);
        const LayerEventList after = collect(stack, 3);
        CHECK_FALSE(anyFromLayer(after, 1));
        // The base layer keeps advancing and reports its own crossing once.
        CHECK(countEvent(after, "BaseStep", 0) == 1);
    }

    TEST_CASE("a paused overlay layer reports no events through the stack")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeClip();
        const auto data = makeTwoLayerData({{"BaseStep", 0.45f, ""}}, {{"Footstep", 0.25f, ""}});

        animation::AnimationLayerStack stack;
        stack.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(stack.isInitialized());

        REQUIRE(advanceUntilFired(stack, 5));
        REQUIRE(countEvent(firedNow(stack), "Footstep", 1) == 1);

        auto* overlay = stack.getLayerStateMachine(1);
        REQUIRE(overlay != nullptr);
        overlay->pause();

        const LayerEventList after = collect(stack, 3);
        CHECK_FALSE(anyFromLayer(after, 1));
        CHECK(countEvent(after, "BaseStep", 0) == 1);
    }

    TEST_CASE("queued events reach this binary's dispatcher once, with the firing layer's state")
    {
        const OutboxDrain drain;

        std::vector<ReceivedEvent> received;
        const events::ScopedSubscription subscription(
            events::EventDispatcher::instance().subscribe<events::animation::AnimationEventFiredNotification>(
                [&received](const events::animation::AnimationEventFiredNotification& notification)
                {
                    received.push_back({notification.entity.id, notification.eventName,
                                        notification.stateName, notification.payload});
                }));

        {
            const auto skeleton = makeSkeleton();
            const auto clip = makeClip();
            const auto data = makeTwoLayerData({{"BaseStep", 0.45f, ""}}, {{"Footstep", 0.25f, "LeftFoot"}});

            animation::AnimationLayerStack stack;
            stack.initialize(data, &skeleton, loaderFor(clip));
            REQUIRE(advanceUntilFired(stack, 5));

            animation::RuntimeAnimatorSystem::instance().queueFiredEvents(entt::entity{42}, stack);
        }
        // The stack and its events are gone: the outbox holds copies. Queueing published nothing.
        CHECK(received.empty());

        controllers::AnimatorSystemController::publishFiredAnimationEvents();
        REQUIRE(received.size() == 1u);
        CHECK(received[0].entityId == 42u);
        CHECK(received[0].eventName == "Footstep");
        CHECK(received[0].stateName == "Wave"); // the overlay's state, not the base layer's "Idle"
        CHECK(received[0].payload == "LeftFoot");

        // The batch was taken: a second drain publishes nothing.
        controllers::AnimatorSystemController::publishFiredAnimationEvents();
        CHECK(received.size() == 1u);
    }

    TEST_CASE("nothing compiled into Animation.dll publishes animation events")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        std::size_t scanned = 0;
        for (const char* folder : {"VFEngine/graphics/animation", "VFEngine/utilities/animator"})
        {
            for (const auto& entry : fs::recursive_directory_iterator(*root / folder))
            {
                const fs::path extension = entry.path().extension();
                if (!entry.is_regular_file() || (extension != ".cpp" && extension != ".hpp"))
                    continue;
                ++scanned;
                CAPTURE(entry.path().string());
                const std::string code = repo_scan::stripComments(repo_scan::readFile(entry.path()));
                CHECK(code.find("AnimationEventFiredNotification") == std::string::npos);
                CHECK(code.find(".publish(") == std::string::npos);
                CHECK(code.find("->publish(") == std::string::npos);
            }
        }
        CHECK(scanned > 10u);
    }

    TEST_CASE("the EXE drains the outbox once after the socket update, and every advanced stack queues its events once")
    {
        const std::string prepare = compactSource("VFEngine/graphics/controllers/offscreen/FramePreparationSystem.cpp");
        CHECK(countOf(prepare, "publishFiredAnimationEvents(") == 1u);
        // Inside the animation block, after its if/else, so it runs every frame.
        CHECK(prepare.find("animatorSystem.updateSocketAttachments();"
                           "AnimatorSystemController::publishFiredAnimationEvents();}") != std::string::npos);

        const std::string drain = compactSource("VFEngine/graphics/controllers/AnimatorSystemControllerEvents.cpp");
        CHECK(drain.find("voidAnimatorSystemController::publishFiredAnimationEvents(){") != std::string::npos);
        CHECK(drain.find("animation::RuntimeAnimatorSystem::instance().takeFiredAnimationEvents();") != std::string::npos);
        CHECK(drain.find("dispatcher.publish(notification);") != std::string::npos);

        // VK-1838: one pass advances leaders (update) and followers (advanceWithoutPose); after the join and the palette
        // copy, ONE loop queues every stack that advanced this frame. VK-1850: that is every playing one; those without a
        // pose (off screen, LOD-throttled, LOD-interpolated) advance in a second pass and join the list here.
        const std::string eval = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp");
        const std::size_t definition = eval.find("voidRuntimeAnimatorSystem::evaluateLeadersAndSync(");
        const std::size_t advance = eval.find("if(i<leaderCount)leadersToEvaluate[i].second->update(deltaTime);"
                                              "elsefollowersToSync[i-leaderCount].second->advanceWithoutPose(deltaTime);");
        const std::size_t fork = eval.find("threading::JobSystem::instance().parallelFor(stackCount,");
        const std::size_t paletteCopy = eval.find("followerIt->second->getMutableBoneMatrices()=leaderMatrices;");
        const std::size_t queue = eval.find("frame.posed=std::move(leadersToEvaluate);"
                                            "frame.posed.insert(frame.posed.end(),followersToSync.begin(),followersToSync.end());"
                                            "frame.advanced=frame.posed;"
                                            "frame.advanced.insert(frame.advanced.end(),advanceOnly.begin(),advanceOnly.end());"
                                            "for(constauto&[entity,anim]:frame.advanced){queueFiredEvents(entity,*anim);}}");
        const std::size_t cacheDefinition = eval.find("voidRuntimeAnimatorSystem::cachePosesAndInterpolate(");
        REQUIRE(definition != std::string::npos);
        REQUIRE(advance != std::string::npos);
        REQUIRE(fork != std::string::npos);
        REQUIRE(paletteCopy != std::string::npos);
        REQUIRE(queue != std::string::npos);
        REQUIRE(cacheDefinition != std::string::npos);
        CHECK(definition < advance);
        CHECK(advance < fork);
        CHECK(fork < paletteCopy);
        CHECK(paletteCopy < queue);
        CHECK(queue < cacheDefinition);
        CHECK(eval.find("evaluateLeadersAndSync(leadersToEvaluate,followersToSync,advanceOnly,frame,deltaTime);"
                        "cachePosesAndInterpolate(frame.posed,lodInterpolateEntities);") != std::string::npos);

        // The definition and that one loop are the only uses: the parallel passes never queue.
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        std::size_t uses = 0;
        for (const auto& entry : fs::directory_iterator(*root / "VFEngine" / "graphics" / "animation"))
        {
            if (entry.is_regular_file() && entry.path().extension() == ".cpp")
                uses += countOf(repo_scan::stripComments(repo_scan::readFile(entry.path())), "queueFiredEvents(");
        }
        CHECK(uses == 2u);
        CHECK(countOf(eval, "queueFiredEvents(") == 1u);
        CHECK(compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystem.cpp")
                  .find("voidRuntimeAnimatorSystem::queueFiredEvents(entt::entityentity,constAnimationLayerStack&stack){")
              != std::string::npos);
    }
}
