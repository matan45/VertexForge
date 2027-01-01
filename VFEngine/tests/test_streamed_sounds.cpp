#include <doctest.h>

#include "test_scene_ownership_fixture.hpp"

#include "asset/AssetRef.hpp"
#include "events/audio/AudioSnapshotEvents.hpp"

#include <set>
#include <vector>

// The sound of an audio source ends when its sector goes, also below the root of a streamed entity. A loop goes on when
// the sector is back, and the script that starts it again finds it there instead of adding a second one.

using namespace world_test;

namespace
{
    namespace snapshot = events::audio::snapshot;

    // What the audio service would be playing.
    struct Sounds
    {
        std::set<uint64_t> playing;
        std::vector<glm::vec3> resumedAt;
        float soughtTo = 0.0f;
        uint64_t last = 100;

        uint64_t play()
        {
            playing.insert(++last);
            return last;
        }

        Sounds()
        {
            auto& d = events::EventDispatcher::instance();
            d.registerCommandHandler<snapshot::FadeOutAudioCommand>(
                [this](const snapshot::FadeOutAudioCommand& command) { playing.erase(command.handleId); });
            d.registerCommandHandler<snapshot::PlayRestoredAudio3DCommand>(
                [this](const snapshot::PlayRestoredAudio3DCommand& command) -> uint64_t
                {
                    resumedAt.push_back(command.position);
                    return play();
                });
            d.registerCommandHandler<snapshot::PlayRestoredAudio2DCommand>(
                [this](const snapshot::PlayRestoredAudio2DCommand&) -> uint64_t { return play(); });
            d.registerCommandHandler<snapshot::SeekAudioCommand>(
                [this](const snapshot::SeekAudioCommand& command) { soughtTo = command.seconds; });
            d.registerQueryHandler<snapshot::GetAudioPlaybackPositionQuery>(
                [](const snapshot::GetAudioPlaybackPositionQuery&) { return 1.5f; });
            d.registerQueryHandler<snapshot::IsAudioPlayingQuery>(
                [this](const snapshot::IsAudioPlayingQuery& query) { return playing.contains(query.handleId); });
        }
        ~Sounds()
        {
            auto& d = events::EventDispatcher::instance();
            d.unregisterCommandHandler<snapshot::FadeOutAudioCommand>();
            d.unregisterCommandHandler<snapshot::PlayRestoredAudio3DCommand>();
            d.unregisterCommandHandler<snapshot::PlayRestoredAudio2DCommand>();
            d.unregisterCommandHandler<snapshot::SeekAudioCommand>();
            d.unregisterQueryHandler<snapshot::GetAudioPlaybackPositionQuery>();
            d.unregisterQueryHandler<snapshot::IsAudioPlayingQuery>();
        }
    };

    template <typename TSource>
    void checkStreamedSound(bool onChild, bool loop)
    {
        OwnershipFixture f("VertexForge_VK1950_Sounds");
        Sounds sounds;
        f.createWorld();
        const auto root = f.createEntity("Radio", homePosition);
        const auto child = f.createEntity("Speaker", glm::vec3(0.0f, 2.0f, 0.0f), root);
        const uint64_t uuid = f.uuidOf(onChild ? child : root);
        auto& authored = f.registry().emplace<TSource>(f.raw(onChild ? child : root));
        authored.loop = loop;
        authored.audioRef = asset::AssetRef::fromPath("Assets/music.vfAudio");
        REQUIRE(f.save());

        const auto source = [&]() -> TSource& { return f.registry().get<TSource>(f.raw(f.live(uuid))); };
        const auto lookAndWait = [&](const glm::vec3& position, bool there)
        {
            f.lookFrom(position);
            REQUIRE(f.updateUntil([&] { return f.alive(uuid) == there && !f.isLoading(); }));
        };

        f.lookFrom(homePosition);
        f.play();
        lookAndWait(homePosition, true);
        source().activeHandle = sounds.play(); // as the audio functions of a script do
        source().isPlaying = true;

        lookAndWait(glm::vec3(5000.0f, 0.0f, 5000.0f), false);
        CHECK(sounds.playing.empty());

        lookAndWait(homePosition, true);
        CHECK(sounds.playing.size() == (loop ? 1 : 0));
        CHECK(source().activeHandle == (loop ? sounds.last : 0));
        CHECK(sounds.soughtTo == (loop ? 1.5f : 0.0f));
        for (const glm::vec3& position : sounds.resumedAt)
            CHECK(glm::distance(position, homePosition + glm::vec3(0.0f, onChild ? 2.0f : 0.0f, 0.0f)) < 0.01f);
        f.stop();
    }
}

TEST_SUITE("StreamedSounds")
{
    TEST_CASE("VK-1950: the sound of a streamed entity ends with its sector, and a loop goes on when it is back")
    {
        bool onChild = false;
        SUBCASE("root") {}
        SUBCASE("child") { onChild = true; }
        for (const bool loop : {true, false})
        {
            CAPTURE(loop);
            checkStreamedSound<components::AudioSource3DComponent>(onChild, loop);
            checkStreamedSound<components::AudioSource2DComponent>(onChild, loop);
        }
    }
}
