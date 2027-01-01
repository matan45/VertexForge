#include <doctest.h>

#include "test_play_scene_fixture.hpp"

#include <events/audio/AudioEvents.hpp>
#include <events/audio/AudioSnapshotEvents.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>

#include <algorithm>
#include <utility>

// Only the component of an audio source has the handle of its sound: a loop that outlived it played on in Edit mode, and
// the next Play started a second one. Stop ends all sounds of the game, a scene change in the game only the loops.

using namespace world_test;

namespace
{
    using Handles = std::vector<uint64_t>;
    using Source2D = components::AudioSource2DComponent;
    using Source3D = components::AudioSource3DComponent;

    struct SoundFixture : PlaySceneFixture
    {
        Handles ended; // in order, also one that is ended twice

        explicit SoundFixture(const char* directory) : PlaySceneFixture(directory)
        {
            dispatcher().registerCommandHandler<events::audio::snapshot::FadeOutAudioCommand>(
                [this](const events::audio::snapshot::FadeOutAudioCommand& fade) { ended.push_back(fade.handleId); });
            dispatcher().registerCommandHandler<events::audio::StopSoundCommand>(
                [this](const events::audio::StopSoundCommand& command) { ended.push_back(command.handle.id); });
            REQUIRE(persistence.newScene());
        }
        ~SoundFixture()
        {
            dispatcher().unregisterCommandHandler<events::audio::snapshot::FadeOutAudioCommand>();
            dispatcher().unregisterCommandHandler<events::audio::StopSoundCommand>();
        }

        // As the audio functions of a script leave the component.
        template <typename TSource>
        static void startSound(entt::entity entity, uint64_t handle, bool loop = true)
        {
            auto& source = registry().get_or_emplace<TSource>(entity);
            source.loop = loop;
            source.activeHandle = handle;
            source.isPlaying = true;
        }

        Handles endedSorted() const
        {
            Handles handles = ended;
            std::ranges::sort(handles);
            return handles;
        }

        // What a script does in onDestroy: the scripts end in this notification.
        template <typename TAction>
        static auto atStop(TAction action)
        {
            return events::ScopedSubscription(dispatcher().subscribe<events::editor::EditorModeChangedNotification>(
                [action](const events::editor::EditorModeChangedNotification& changed)
                {
                    if (changed.currentMode == services::EditorMode::Edit)
                        action();
                }));
        }
    };
}

TEST_SUITE("SceneSounds")
{
    TEST_CASE("the sounds of the game end at Stop")
    {
        SoundFixture f("VertexForge_SoundsStop");
        const auto music = f.createEntity("Music", glm::vec3(0.0f));
        const auto engine = f.createEntity("Engine", glm::vec3(0.0f), music);
        const auto hidden = f.createEntity("Hidden", glm::vec3(0.0f));
        f.registry().emplace<Source2D>(f.raw(f.createEntity("Silent", glm::vec3(0.0f))));

        SUBCASE("running") { f.play(); }
        SUBCASE("paused")
        {
            f.play();
            f.mode.setPaused(true);
        }
        SUBCASE("without a snapshot of the scene")
        {
            f.dispatcher().registerCommandHandler<events::scene::CaptureSceneSnapshotCommand>(
                [](const events::scene::CaptureSceneSnapshotCommand&) { return false; });
            f.play();
        }
        f.startSound<Source2D>(f.raw(music), 11);
        f.startSound<Source3D>(f.raw(engine), 12, false);
        f.startSound<Source2D>(f.raw(hidden), 13, false); // both kinds on one entity
        f.startSound<Source3D>(f.raw(hidden), 14);
        f.registry().get<components::NameComponent>(f.raw(hidden)).isActive = false;
        REQUIRE(f.ended.empty());

        f.stop();
        CHECK(f.endedSorted() == Handles{11, 12, 13, 14});
        for (const auto [entity, source] : f.registry().view<Source2D>().each())
            CHECK(source.activeHandle == 0);

        f.play();
        f.stop();
        CHECK(f.ended.size() == 4);
    }

    TEST_CASE("the sounds end after onDestroy of the scripts")
    {
        SoundFixture f("VertexForge_SoundsOnDestroy");
        const entt::entity fading = f.raw(f.createEntity("EndsItself", glm::vec3(0.0f)));
        const entt::entity last = f.raw(f.createEntity("LastSound", glm::vec3(0.0f)));
        f.play();
        f.startSound<Source2D>(fading, 21);

        uint64_t seenByScript = 0;
        const auto script = f.atStop([&, fading, last]
        {
            auto& source = f.registry().get<Source2D>(fading);
            seenByScript = std::exchange(source.activeHandle, 0);
            f.startSound<Source2D>(last, 22);
        });
        f.stop();
        CHECK(seenByScript == 21); // still alive for the script
        CHECK(f.ended == Handles{22});
    }

    TEST_CASE("the sound in an open prefab goes on at Stop")
    {
        SoundFixture f("VertexForge_SoundsPrefab");
        const entt::entity window = f.registry().create();
        f.registry().emplace<components::PreviewSandboxTagComponent>(window);
        const entt::entity part = f.registry().create();
        f.registry().emplace<components::ParentComponent>(part).parent = window;
        const entt::entity inScene = f.raw(f.createEntity("InScene", glm::vec3(0.0f)));

        f.play();
        f.startSound<Source2D>(window, 31);
        f.startSound<Source3D>(part, 32);
        f.startSound<Source3D>(inScene, 33);
        f.stop();
        CHECK(f.ended == Handles{33});
        CHECK(f.registry().get<Source2D>(window).activeHandle == 31);
        CHECK(f.registry().get<Source3D>(part).isPlaying);

        f.registry().destroy(part);
        f.registry().destroy(window);
    }

    TEST_CASE("the loops of a scene end when a script loads another one, its other sounds are heard to their end")
    {
        SoundFixture f("VertexForge_SoundsNextScene");
        const std::string next = f.saveFlatScene("Next.vfScene");
        REQUIRE(f.persistence.newScene());
        const entt::entity first = f.raw(f.createEntity("First", glm::vec3(0.0f)));
        f.play();
        f.startSound<Source2D>(first, 41);
        f.startSound<Source3D>(first, 42, false);

        SUBCASE("as Scene.load does it: a new scene, then the load")
        {
            REQUIRE(f.dispatcher().execute(events::scene::NewSceneCommand{}));
            CHECK(f.ended == Handles{41});
            REQUIRE(f.persistence.loadScene(next));
        }
        SUBCASE("only the load")
        {
            REQUIRE(f.persistence.loadScene(next));
            CHECK(f.ended.empty()); // the load only waits: the game goes on
        }
        f.persistence.update();
        CHECK(f.ended == Handles{41});

        const entt::entity second = f.raw(f.createEntity("Second", glm::vec3(0.0f)));
        f.startSound<Source2D>(second, 43);
        f.startSound<Source3D>(second, 44, false);
        f.stop();
        CHECK(f.ended == Handles{41, 43, 44});
    }

    TEST_CASE("the sounds of an additive scene end at Stop")
    {
        SoundFixture f("VertexForge_SoundsAdditive");
        const std::string annex = f.saveFlatScene("Annex.vfScene");
        REQUIRE(f.persistence.newScene());
        f.play();
        REQUIRE(f.persistence.loadSceneAdditive(annex, "Annex"));
        f.persistence.update();

        entt::entity added = entt::null;
        for (const auto [entity, name] : f.registry().view<components::NameComponent>().each())
        {
            if (name.name == "FromFile")
                added = entity;
        }
        REQUIRE(added != entt::null);
        f.startSound<Source3D>(added, 51);
        f.stop();
        CHECK(f.ended == Handles{51});
    }

    TEST_CASE("Stop works without an audio service")
    {
        SoundFixture f("VertexForge_SoundsNoAudio");
        const entt::entity entity = f.raw(f.createEntity("Music", glm::vec3(0.0f)));
        f.dispatcher().unregisterCommandHandler<events::audio::snapshot::FadeOutAudioCommand>();
        f.dispatcher().unregisterCommandHandler<events::audio::StopSoundCommand>();
        f.play();
        f.startSound<Source2D>(entity, 61);
        f.stop();
        CHECK(f.ended.empty());
        CHECK(f.registry().view<Source2D>().empty());
    }
}
