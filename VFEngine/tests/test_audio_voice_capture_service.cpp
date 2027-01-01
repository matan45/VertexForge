#include <doctest.h>

#include "events/EventDispatcher.hpp"
#include "events/audio/AudioSettingsEvents.hpp"
#include "events/audio/VoiceCaptureEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "data/EntityConversion.hpp"
#include "impl/audio/AudioServiceImpl.hpp"
#include "components/Components.hpp"
#include "scene/EntityRegistry.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1818: AudioServiceImpl turns the votes of the Audio Debug window and of the agent into calls to the audio
// provider (the votes alone: test_voice_capture_owners), and the agent's vote ends with the MCP server.
// At the end: the sounds of an entity that is deleted (those of a whole scene: test_scene_sounds).
namespace
{
    // No audio device: only isInitialized(), setVoiceDebugEnabled() and the ends of sounds matter here.
    class FakeAudioProvider : public services::IAudioProvider
    {
    public:
        bool deviceOpen = true;
        std::vector<bool> captureCalls;
        std::vector<services::AudioHandleId> ended;

        bool isInitialized() const override { return deviceOpen; }
        void setVoiceDebugEnabled(bool enabled) override { captureCalls.push_back(enabled); }

        bool init() override { return true; }
        void cleanUp() override {}
        void update() override {}

        services::AudioHandleId playSound3D(const std::string&, const glm::vec3&,
                                            const services::AudioPlayParams&) override { return 0; }
        services::AudioHandleId playStreamingSound(const std::string&, const services::AudioPlayParams&) override
        {
            return 0;
        }

        void stopSound(services::AudioHandleId handle) override { ended.push_back(handle); }
        void fadeOutAndRelease(services::AudioHandleId handle, float) override { ended.push_back(handle); }
        void pauseSound(services::AudioHandleId) override {}
        void resumeSound(services::AudioHandleId) override {}
        bool isPlaying(services::AudioHandleId) const override { return false; }
        types::SoundStatus getSoundStatus(services::AudioHandleId) const override { return {}; }
        void setVolume(services::AudioHandleId, float) override {}
        void setPitch(services::AudioHandleId, float) override {}
        void setSourceTransform(services::AudioHandleId, const glm::vec3&, const glm::vec3&,
                                const glm::vec3&) override {}
        void setSourceOcclusion(services::AudioHandleId, float, float, float) override {}
        void setListenerPosition(const glm::vec3&, const glm::vec3&, const glm::vec3&, const glm::vec3&) override {}

        float getPlaybackPosition(services::AudioHandleId) const override { return 0.0f; }
        bool setPlaybackPosition(services::AudioHandleId, float) override { return false; }
        float getDuration(services::AudioHandleId) const override { return 0.0f; }

        void applySettings(const types::AudioSettings&) override {}
        types::AudioSettings getCurrentSettings() const override { return {}; }
        types::AudioHrtfStatus getHrtfStatus() const override { return types::AudioHrtfStatus::Disabled; }
        types::AudioVoiceStats getVoiceStats() const override { return {}; }
        std::vector<types::AudioVoiceRow> getActiveVoices() const override { return {}; }

        void createBus(const std::string&, const std::string&) override {}
        void setBusVolume(const std::string&, float) override {}
        void setBusMuted(const std::string&, bool) override {}
        void setBusSoloed(const std::string&, bool) override {}
        float getBusVolume(const std::string&) const override { return 1.0f; }
        bool isBusMuted(const std::string&) const override { return false; }
        bool isBusSoloed(const std::string&) const override { return false; }
        std::vector<std::string> getBusNames() const override { return {}; }
        std::vector<types::AudioBusLevel> getBusLevels() const override { return {}; }
        void setBusDuck(const std::string&, const types::BusDuckConfig&) override {}
        void removeBusDuck(const std::string&) override {}
        std::optional<types::BusDuckConfig> getBusDuck(const std::string&) const override { return std::nullopt; }
        void saveMixSnapshot(const std::string&) override {}
        void loadMixSnapshot(const std::string&) override {}
        void deleteMixSnapshot(const std::string&) override {}
        std::vector<std::string> getSnapshotNames() const override { return {}; }

        bool addBusEffect(const std::string&, const types::BusEffectConfig&) override { return false; }
        bool removeBusEffect(const std::string&, uint32_t) override { return false; }
        bool updateBusEffect(const std::string&, uint32_t, const types::BusEffectConfig&) override { return false; }
        bool setBusEffectEnabled(const std::string&, uint32_t, bool) override { return false; }
        bool setBusEffectWetDry(const std::string&, uint32_t, float) override { return false; }
        std::vector<types::BusEffectConfig> getBusEffectChain(const std::string&) const override { return {}; }
        int getMaxEffectsPerBus() const override { return 0; }

        void* getReverbZoneManager() override { return nullptr; }
    };

    // The service never unregisters its handlers.
    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    struct CaptureFixture
    {
        DispatcherScope dispatcherScope;
        FakeAudioProvider provider;
        services::AudioServiceImpl service{&provider};

        CaptureFixture() { service.registerEventHandlers(); }

        void window(bool enabled)
        {
            events::audio::SetVoiceDebugEnabledCommand command;
            command.enabled = enabled;
            events::EventDispatcher::instance().execute(command);
        }

        bool agent(bool enabled)
        {
            events::audio::SetAgentVoiceCaptureCommand command;
            command.enabled = enabled;
            return events::EventDispatcher::instance().execute(command);
        }

        events::audio::VoiceCaptureState state() const
        {
            return events::EventDispatcher::instance().query(events::audio::GetVoiceCaptureStateQuery{});
        }
    };

    // An engine source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("AudioVoiceCaptureService")
{
    TEST_CASE("closing the window keeps the agent's capture running")
    {
        CaptureFixture fixture;
        fixture.window(true);
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true});
        CHECK(fixture.agent(true));
        fixture.window(false);
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true}); // the provider heard nothing more
        CHECK_FALSE(fixture.state().editorWindow);
        CHECK(fixture.state().agent);

        CHECK(fixture.agent(false));
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true, false});
        CHECK_FALSE(fixture.state().agent);
    }

    TEST_CASE("the agent switching off keeps an open window's list")
    {
        CaptureFixture fixture;
        CHECK(fixture.agent(true));
        fixture.window(true);
        CHECK(fixture.agent(false));
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true});
        CHECK(fixture.state().editorWindow);

        fixture.window(false);
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true, false});
    }

    TEST_CASE("a switch repeated never reaches the provider")
    {
        CaptureFixture fixture;
        CHECK(fixture.agent(false)); // what the editor sends whenever the MCP server stops
        CHECK(fixture.provider.captureCalls.empty());
        CHECK(fixture.agent(true));
        CHECK(fixture.agent(true));
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true});
    }

    TEST_CASE("without an audio device no vote is stored")
    {
        CaptureFixture fixture;
        fixture.provider.deviceOpen = false;
        CHECK_FALSE(fixture.agent(true));
        fixture.window(true);
        CHECK(fixture.provider.captureCalls.empty());
        CHECK_FALSE(fixture.state().available);

        // A stored vote would hide the next one: the switch would seem to be on already.
        fixture.provider.deviceOpen = true;
        CHECK(fixture.state().available);
        CHECK_FALSE(fixture.state().agent);
        CHECK_FALSE(fixture.state().editorWindow);
        CHECK(fixture.agent(true));
        CHECK(fixture.provider.captureCalls == std::vector<bool>{true});
    }

    TEST_CASE("the agent's capture ends whenever the MCP server stops")
    {
        const std::string host = compactSource("editor/mcp/EditorMcpHost.cpp");
        const size_t apply = host.find("voidEditorMcpHost::applyEndpoint(");
        const size_t shutdown = host.find("voidEditorMcpHost::shutdown(");
        const size_t status = host.find("EditorMcpHost::status()const");
        REQUIRE(apply != std::string::npos);
        REQUIRE(shutdown != std::string::npos);
        REQUIRE(status != std::string::npos);
        REQUIRE(apply < shutdown);
        REQUIRE(shutdown < status);

        // Switched off, a bad port and a restart: all after the one release.
        const std::string applyBody = host.substr(apply, shutdown - apply);
        const size_t unchanged = applyBody.find("if(running&&endpoint==active)return;");
        const size_t release = applyBody.find("releaseVoiceCapture();");
        REQUIRE(unchanged != std::string::npos);
        REQUIRE(release != std::string::npos);
        CHECK(unchanged < release); // a server that goes on keeps the capture
        const size_t retire = applyBody.find("service->retire();");
        const size_t start = applyBody.find("service->start(");
        REQUIRE(retire != std::string::npos);
        REQUIRE(start != std::string::npos);
        CHECK(release < retire);
        CHECK(release < start);
        // VK-1956: stop() waits for the running calls and drops what they announce; only the exit may do that.
        CHECK(applyBody.find("service->stop()") == std::string::npos);

        // A call that outlives the switched-off server can take the capture again.
        const size_t drain = host.find("voidEditorMcpHost::drain(");
        REQUIRE(drain != std::string::npos);
        REQUIRE(drain < apply);
        const std::string drainBody = host.substr(drain, apply - drain);
        const size_t pump = drainBody.find("service->drain();");
        const size_t late =
            drainBody.find("if(hadRetired&&!service->hasRetired()&&!service->isRunning())releaseVoiceCapture();");
        REQUIRE(pump != std::string::npos);
        REQUIRE(late != std::string::npos);
        CHECK(pump < late);

        const std::string shutdownBody = host.substr(shutdown, status - shutdown);
        CHECK(shutdownBody.find("releaseVoiceCapture();") != std::string::npos);

        // At exit the audio service must still be there to hear it.
        const std::string handler = compactSource("editor/handlers/EditorHandler.cpp");
        const size_t hostStops = handler.find("mcpHost->shutdown();");
        const size_t audioGone = handler.find("audioService.reset();");
        REQUIRE(hostStops != std::string::npos);
        REQUIRE(audioGone != std::string::npos);
        CHECK(hostStops < audioGone);
    }
}

TEST_SUITE("SoundsOfDeletedEntities")
{
    TEST_CASE("a delete ends the loops of the entity and lets its other sounds finish")
    {
        CaptureFixture fixture;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity entity = registry.create();
        auto& flat = registry.emplace<components::AudioSource2DComponent>(entity);
        auto& placed = registry.emplace<components::AudioSource3DComponent>(entity);
        flat.activeHandle = 11;
        placed.activeHandle = 12;
        flat.isPlaying = placed.isPlaying = true;

        std::vector<services::AudioHandleId> expected;
        SUBCASE("both loop")
        {
            flat.loop = placed.loop = true;
            expected = {11, 12};
        }
        SUBCASE("only the 2D sound loops")
        {
            flat.loop = true;
            expected = {11};
        }
        SUBCASE("only the 3D sound loops")
        {
            placed.loop = true;
            expected = {12};
        }
        SUBCASE("an explosion that deletes its entity is heard to its end") {}
        SUBCASE("a loop that does not play")
        {
            flat.loop = placed.loop = true;
            flat.activeHandle = placed.activeHandle = 0;
        }

        events::scene::EntityDeletedNotification deleted;
        deleted.entity = services::internal::toHandle(entity);
        events::EventDispatcher::instance().publish(deleted);
        events::EventDispatcher::instance().publish(deleted);
        CHECK(fixture.provider.ended == expected); // once

        registry.destroy(entity);
        events::EventDispatcher::instance().publish(deleted);
        CHECK(fixture.provider.ended == expected);
    }
}
