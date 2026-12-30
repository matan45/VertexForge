#include <doctest.h>
#include <ostream> // doctest stringifies nlohmann::json through operator<<

#include "protocol/ArgReader.hpp"
#include "tools/WorldToolSupport.hpp"

#include "world/WorldDefinitionSerialization.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

// VK-1845: world_set_streaming accepts exactly the ranges of streamingTable(), so every value an agent can set must
// come back unchanged from world_save + world_load; otherwise world_get reports a value the agent never set. The
// table is driven to all-minimum and all-maximum through its own FieldDesc::set, as test_mcp_render_settings_ranges
// does.
namespace
{
    namespace fs = std::filesystem;
    namespace env = mcp::tools::env;
    using namespace mcp::tools::worldtool;
    using json = nlohmann::json;

    enum class Bound
    {
        Min,
        Max
    };

    StreamingSettings boundSettings(Bound bound)
    {
        StreamingSettings settings;
        for (const env::FieldDesc<StreamingSettings>& field : streamingTable().fields)
        {
            const double limit = bound == Bound::Min ? field.min : field.max;
            switch (field.kind)
            {
            case env::FieldKind::Bool:
                field.set(settings, bound == Bound::Max);
                break;
            case env::FieldKind::Float:
                field.set(settings, limit);
                break;
            case env::FieldKind::Int:
            case env::FieldKind::UInt:
                field.set(settings, static_cast<int64_t>(limit));
                break;
            default:
                FAIL("a kind this test does not know: " << std::string(field.key));
            }
        }
        return settings;
    }

    struct ScratchFolder
    {
        fs::path root = fs::temp_directory_path() / "vf_mcp_world_ranges";

        ScratchFolder()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root, ec);
        }

        ~ScratchFolder()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };
}

TEST_CASE("mcp world ranges: every streaming key at its minimum and maximum survives a .vfworld round trip")
{
    const ScratchFolder scratch;
    for (const Bound bound : {Bound::Min, Bound::Max})
    {
        const std::string name = bound == Bound::Min ? "min" : "max";
        CAPTURE(name);
        const StreamingSettings settings = boundSettings(bound);
        const json expected = env::toJson(streamingTable(), settings);
        const world::SectorStreamingConfig config = withStreamingSettings({}, settings);
        CHECK(streamingJson(config) == expected);

        world::SectorStreamingConfig sanitized = config;
        world::sanitizeStreamingConfig(sanitized);
        CHECK(streamingJson(sanitized) == expected);

        world::WorldDefinition definition;
        definition.name = name;
        definition.primaryGrid().streamingConfig = config;
        world::GridDefinition second;
        second.name = "Clutter";
        second.streamingConfig = config;
        definition.grids.push_back(second);

        const std::string path = (scratch.root / (name + ".vfworld")).string();
        REQUIRE(world::WorldDefinitionSerialization::save(definition, path));
        world::WorldDefinition loaded;
        REQUIRE(world::WorldDefinitionSerialization::load(path, loaded));
        REQUIRE(loaded.grids.size() == 2);
        CHECK(streamingJson(loaded.grids[0].streamingConfig) == expected);
        CHECK(streamingJson(loaded.grids[1].streamingConfig) == expected);
    }
}

TEST_CASE("mcp world ranges: what world_get reports at the bounds is accepted back")
{
    const StreamingSettings defaults = streamingSettings({});
    for (const Bound bound : {Bound::Min, Bound::Max})
    {
        const json patch = env::toJson(streamingTable(), boundSettings(bound));
        CAPTURE(patch.dump());
        StreamingSettings staged;
        REQUIRE_NOTHROW(staged = patchStreaming(defaults, patch));
        CHECK(env::toJson(streamingTable(), staged) == patch);
    }
}

TEST_CASE("mcp world ranges: the radii are checked together, and only when one changes")
{
    StreamingSettings base = streamingSettings({});
    base.loadRadius = 4.0f;
    base.prefetchRadius = 0.0f;
    base.unloadRadius = 5.0f;

    CHECK_THROWS_AS(patchStreaming(base, {{"unloadRadius", 4}}), mcp::ArgError);
    CHECK_THROWS_AS(patchStreaming(base, {{"loadRadius", 5}}), mcp::ArgError);
    CHECK_THROWS_AS(patchStreaming(base, {{"prefetchRadius", 3}}), mcp::ArgError); // below loadRadius
    CHECK_THROWS_AS(patchStreaming(base, {{"prefetchRadius", 5}}), mcp::ArgError); // reaches unloadRadius
    CHECK_NOTHROW(patchStreaming(base, {{"prefetchRadius", 6}, {"unloadRadius", 7}}));

    // A hand-edited file with odd radii stays editable otherwise.
    base.unloadRadius = 3.0f;
    CHECK(patchStreaming(base, {{"maxLoadsPerFrame", 7}}).maxLoadsPerFrame == 7);
}

TEST_CASE("mcp world ranges: a new loadRadius keeps a config without read-ahead without it")
{
    // How a session override reads back: prefetchRadius 0 spelled out as loadRadius.
    StreamingSettings base = streamingSettings({});
    base.loadRadius = 4.0f;
    base.prefetchRadius = 4.0f;
    base.unloadRadius = 5.0f;

    CHECK(patchStreaming(base, {{"loadRadius", 2}}).prefetchRadius == 0.0f);
    CHECK(patchStreaming(base, {{"loadRadius", 6}, {"unloadRadius", 8}}).prefetchRadius == 0.0f);
    CHECK(patchStreaming(base, {{"loadRadius", 2}, {"prefetchRadius", 4}}).prefetchRadius == 4.0f);
    CHECK(patchStreaming(base, {{"maxLoadsPerFrame", 7}}).prefetchRadius == 4.0f);

    base.prefetchRadius = 4.5f; // a real read-ahead ring stays
    CHECK(patchStreaming(base, {{"loadRadius", 2}}).prefetchRadius == 4.5f);
}

TEST_CASE("mcp world ranges: a status with many unreadable sectors lists the first 20 and counts all")
{
    services::WorldStreamingStatus status;
    for (int32_t x = 0; x < 25; ++x)
    {
        status.failedSectors.emplace_back(uint8_t{0}, world::SectorCoord(x, 1));
    }
    const json shown = statusJson(status);
    REQUIRE(shown.at("failedSectors").size() == 20);
    CHECK(shown.at("failedSectors").at(19) == json({{"grid", 0}, {"sector", {19, 1}}}));
    CHECK(shown.at("failedSectorCount") == 25);
}

TEST_CASE("mcp world ranges: a byte limit that is not whole megabytes reads as a limit and is kept")
{
    world::SectorStreamingConfig config;
    config.maxPrefetchBytes = 1; // 0 would mean no limit
    StreamingSettings settings = streamingSettings(config);
    CHECK(settings.maxPrefetchMB == 1);
    CHECK(withStreamingSettings(config, settings).maxPrefetchBytes == 1);

    settings.maxPrefetchMB = 256;
    CHECK(withStreamingSettings(config, settings).maxPrefetchBytes == 268435456ull);
}
