#include <doctest.h>
#include <world/WorldTypes.hpp>
#include <world/HLODTypes.hpp>
#include <world/WorldSectorManager.hpp>
#include <world/HLODStreamer.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

// ============================================================
// HLODStreamer decision logic (tier bands, cell mapping,
// proxy suppression while base sectors are loaded, hysteresis)
// ============================================================

namespace
{
    constexpr float kSectorSize = 100.0f;

    world::SectorConfig makeSectorConfig()
    {
        world::SectorConfig config;
        config.sectorWorldSize = kSectorSize;
        return config;
    }

    world::SectorStreamingConfig makeStreamConfig()
    {
        world::SectorStreamingConfig config;
        config.loadRadius = 4.0f;
        config.unloadRadius = 5.0f; // proxies only beyond 500 world units
        return config;
    }

    world::HLODConfig singleTierConfig(uint8_t cellSize, float displayRadius)
    {
        world::HLODConfig config;
        config.enabled = true;
        config.tiers = {{0, cellSize, displayRadius, 0.1f}};
        return config;
    }

    world::StreamingSource sourceAt(float x, float z)
    {
        world::StreamingSource source;
        source.position = glm::vec3(x, 0.0f, z);
        return source;
    }

    bool hasAction(const std::vector<world::HLODStreamingAction>& actions,
                   const world::HLODCellCoord& cell, bool isLoad)
    {
        return std::any_of(actions.begin(), actions.end(),
            [&](const world::HLODStreamingAction& a)
            { return a.cellCoord == cell && a.isLoad == isLoad; });
    }

    // The streamer with the default tiers (cells of 1, 2 and 4 sectors, 10, 20 and 40 sectors away).
    struct ThreeTiers
    {
        world::WorldSectorManager manager{makeSectorConfig()};
        world::HLODStreamer streamer;
        world::HLODConfig hlod = world::HLODConfig::defaultConfig();
        std::vector<world::StreamingSource> sources;

        ThreeTiers() { setRadii(10.0f, 20.0f, 40.0f); }

        void setRadii(float fine, float middle, float coarse)
        {
            hlod.enabled = true;
            hlod.tiers[0].displayRadius = fine;
            hlod.tiers[1].displayRadius = middle;
            hlod.tiers[2].displayRadius = coarse;
            streamer.setConfig(makeStreamConfig(), hlod);
        }

        std::vector<world::HLODStreamingAction> lookFrom(std::vector<world::StreamingSource> from)
        {
            sources = std::move(from);
            std::vector<world::HLODStreamingAction> actions;
            streamer.update(sources, manager, makeSectorConfig(), actions);
            return actions;
        }

        int showing(const world::SectorCoord& sector) const
        {
            return static_cast<int>(std::ranges::count_if(hlod.tiers, [&](const world::HLODTierConfig& tier)
                { return streamer.getLoadedProxies().contains(world::sectorToCell(sector, tier)); }));
        }

        // In sectors, to the nearest source.
        float distanceTo(float x, float z) const
        {
            float nearest = 1.0e9f;
            for (const auto& source : sources)
                nearest = std::min(nearest, std::hypot(x - source.position.x, z - source.position.z) / kSectorSize);
            return nearest;
        }

        struct Ground
        {
            int twice = 0;
            int missing = 0; // neither near enough for the sector itself nor beyond the last tier
        };

        Ground ground() const
        {
            Ground result;
            for (int x = -60; x <= 60; ++x)
            {
                for (int z = -60; z <= 60; ++z)
                {
                    const world::SectorCoord sector(x, z);
                    const int shown = showing(sector);
                    result.twice += shown > 1;

                    const auto* loaded = manager.getSector(sector);
                    const bool isReal = loaded && loaded->state == world::SectorState::Loaded;
                    if (isReal)
                    {
                        CHECK(shown == 0);
                        continue;
                    }
                    const auto coarse = world::sectorToCell(sector, hlod.tiers.back());
                    const bool isInReach =
                        distanceTo((static_cast<float>(x) + 0.5f) * kSectorSize, (static_cast<float>(z) + 0.5f) * kSectorSize) >= 5.0f &&
                        distanceTo((static_cast<float>(coarse.x) + 0.5f) * 4.0f * kSectorSize,
                                   (static_cast<float>(coarse.z) + 0.5f) * 4.0f * kSectorSize) <= 40.0f;
                    result.missing += isInReach && shown == 0;
                }
            }
            return result;
        }
    };
}

TEST_SUITE("HLODStreamer")
{
    // ---- VK-1600 review: targetState ----

    TEST_CASE("a prefetch-only source pulls no proxy geometry")
    {
        // registerWorldSourceEx(..., targetState = 1) is documented as "the sector's bytes come
        // into memory, NO entities spawn" - a minimap hover, a speculative pre-warm. An HLOD proxy
        // is rendered geometry, so honouring that contract means emitting nothing for such a
        // source. HLODStreamer never looked at targetState at all, so a prefetch-only source
        // popped terrain-scale proxies into view where the player had never been.
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        world::StreamingSource prefetchOnly = sourceAt(50.0f, 50.0f);
        prefetchOnly.targetState = world::SectorTargetState::Prefetched;

        std::vector<world::StreamingSource> sources{prefetchOnly};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK(actions.empty());
        CHECK(streamer.getLoadedProxies().empty());
    }

    TEST_CASE("a source that wants nothing pulls no proxy geometry")
    {
        // Parity with SectorStreamer::buildSourceEvals and WorldSectorServiceImpl::poolPriorityAt,
        // which both already skipped Unloaded sources. This was the one place that did not.
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        world::StreamingSource disabled = sourceAt(50.0f, 50.0f);
        disabled.targetState = world::SectorTargetState::Unloaded;

        std::vector<world::StreamingSource> sources{disabled};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK(actions.empty());
        CHECK(streamer.getLoadedProxies().empty());
    }

    TEST_CASE("a prefetch-only source cannot keep a proxy an activating source dropped")
    {
        // The keep pass needs the same filter as the want pass, or a prefetch-only source would
        // pin geometry it was never allowed to request in the first place.
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        // Frame 1: a normal source brings a ring of proxies in.
        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE_FALSE(streamer.getLoadedProxies().empty());

        // Frame 2: that source becomes prefetch-only and nothing else wants anything. Every proxy
        // must be released - not held alive by the hysteresis band of a source that cannot see it.
        sources[0].targetState = world::SectorTargetState::Prefetched;
        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK(streamer.getLoadedProxies().empty());
        CHECK_FALSE(actions.empty());
        CHECK(std::all_of(actions.begin(), actions.end(),
                          [](const world::HLODStreamingAction& a) { return !a.isLoad; }));
    }

    TEST_CASE("disabled HLOD config emits nothing")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        world::HLODConfig hlod = singleTierConfig(1, 10.0f);
        hlod.enabled = false;
        streamer.setConfig(makeStreamConfig(), hlod);

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK(actions.empty());
        CHECK(streamer.getLoadedProxies().empty());
    }

    TEST_CASE("proxies load only in the band between unloadRadius and displayRadius")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        // Source at center of sector (0,0); cells on the +X axis have center
        // distance x * 100. Band: [500, 1000].
        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK(hasAction(actions, {7, 0, 0}, true));        // 700: inside band
        CHECK_FALSE(hasAction(actions, {2, 0, 0}, true));  // 200: inside unload radius
        CHECK_FALSE(hasAction(actions, {12, 0, 0}, true)); // 1200: beyond display radius

        CHECK(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));
    }

    TEST_CASE("cellSize 2 maps multiple sectors to one cell")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(2, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        // Cell (3,0) at cellSize 2 covers sectors (6..7, 0..1); center distance 700
        CHECK(hasAction(actions, {3, 0, 0}, true));
    }

    TEST_CASE("proxy suppressed while any covered sector is loaded")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        auto& sector = manager.getOrCreateSector({7, 0});
        sector.state = world::SectorState::Loaded;

        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        CHECK_FALSE(hasAction(actions, {7, 0, 0}, true)); // real geometry wins
        CHECK(hasAction(actions, {8, 0, 0}, true));       // neighbors unaffected
    }

    TEST_CASE("proxy unloads when its sector streams in")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        auto& pending = manager.getOrCreateSector({7, 0}); // exists but unloaded
        CHECK(pending.state == world::SectorState::Unloaded);

        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));

        manager.getSector({7, 0})->state = world::SectorState::Loaded;

        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK(hasAction(actions, {7, 0, 0}, false));
        CHECK_FALSE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));
    }

    TEST_CASE("hysteresis keeps proxies loaded slightly beyond display radius")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        // Cell (10,0): center at x=1050. Source at x=50 -> distance exactly 1000 (= radius)
        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE(streamer.getLoadedProxies().contains(world::HLODCellCoord(10, 0, 0)));

        // Step back 50: distance 1050, beyond radius (1000) but inside hysteresis (1100)
        sources[0] = sourceAt(0.0f, 50.0f);
        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK_FALSE(hasAction(actions, {10, 0, 0}, false));
        CHECK(streamer.getLoadedProxies().contains(world::HLODCellCoord(10, 0, 0)));

        // Step back further: distance 1250, beyond hysteresis -> unload
        sources[0] = sourceAt(-200.0f, 50.0f);
        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK(hasAction(actions, {10, 0, 0}, false));
        CHECK_FALSE(streamer.getLoadedProxies().contains(world::HLODCellCoord(10, 0, 0)));
    }

    TEST_CASE("proxies stay loaded across updates without duplicate load actions")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE(hasAction(actions, {7, 0, 0}, true));

        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK_FALSE(hasAction(actions, {7, 0, 0}, true)); // already loaded, no re-emit
    }

    TEST_CASE("forgetProxy re-emits the load on the next update (invalidation path)")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));

        // HLOD bake invalidated: tracking dropped, so a fresh bake gets re-requested
        streamer.forgetProxy(world::HLODCellCoord(7, 0, 0));
        CHECK_FALSE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));

        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK(hasAction(actions, {7, 0, 0}, true));
    }

    TEST_CASE("clear drops all loaded proxies")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE_FALSE(streamer.getLoadedProxies().empty());

        streamer.clear();
        CHECK(streamer.getLoadedProxies().empty());
    }

    TEST_CASE("multiple tiers track proxies independently by tier id")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;

        world::HLODConfig hlod;
        hlod.enabled = true;
        hlod.tiers = {
            {0, 1, 10.0f, 0.10f},
            {1, 2, 20.0f, 0.03f}};
        streamer.setConfig(makeStreamConfig(), hlod);

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        // Tier 0 owns [500, 1000]: cell (7,0) sits at 700
        CHECK(hasAction(actions, {7, 0, 0}, true));

        // VK-1594: tier 1 owns the ANNULUS (1000, 2000], so it must NOT also claim the area
        // tier 0 already covers. Tier-1 cell (3,0) centres at ~652 - inside tier 0's disc.
        // Before the annulus fix both tiers loaded it and the proxies rendered stacked.
        CHECK_FALSE(hasAction(actions, {3, 0, 1}, true));

        // Tier 1 reaches beyond tier 0's display radius: cell (7,0) tier 1 centre ~1451
        CHECK(hasAction(actions, {7, 0, 1}, true));
        CHECK_FALSE(hasAction(actions, {15, 0, 0}, true));
    }

    TEST_CASE("VK-1955: one tier shows the ground of each sector")
    {
        ThreeTiers t;
        t.lookFrom({sourceAt(50.0f, 50.0f)});
        const auto check = [&]
        {
            const auto ground = t.ground();
            CHECK(ground.twice == 0);
            CHECK(ground.missing == 0);
        };
        check();
        for (uint8_t tier = 0; tier < 3; ++tier)
        {
            CAPTURE(tier);
            CHECK(std::ranges::any_of(t.streamer.getLoadedProxies(),
                                      [&](const world::HLODCellCoord& cell) { return cell.tier == tier; }));
        }

        SUBCASE("on a walk")
        {
            for (int i = 1; i <= 60; ++i)
            {
                CAPTURE(i);
                t.lookFrom({sourceAt(50.0f + 23.0f * static_cast<float>(i), 50.0f - 17.0f * static_cast<float>(i))});
                check();
            }
        }
        SUBCASE("after a jump")
        {
            t.lookFrom({sourceAt(-1260.0f, 910.0f)});
            check();
        }
        SUBCASE("around two sources")
        {
            t.lookFrom({sourceAt(50.0f, 50.0f), sourceAt(1450.0f, 350.0f)});
            check();
            t.lookFrom({sourceAt(90.0f, 50.0f), sourceAt(1300.0f, 350.0f)});
            check();
        }
        SUBCASE("around a sector that stays loaded far away")
        {
            t.manager.getOrCreateSector({26, 1}).state = world::SectorState::Loaded; // in a cell of 4 x 4 sectors
            t.lookFrom({sourceAt(50.0f, 50.0f)});
            check();
            t.manager.getSector({26, 1})->state = world::SectorState::Unloaded;
            t.lookFrom({sourceAt(50.0f, 50.0f)});
            check();
            CHECK(t.streamer.getLoadedProxies().contains(world::HLODCellCoord(6, 0, 2)));
        }
    }

    TEST_CASE("VK-1955: a finer tier that reaches further than a coarser one is shown alone")
    {
        ThreeTiers t;
        SUBCASE("the middle one never begins") { t.setRadii(30.0f, 20.0f, 40.0f); }
        SUBCASE("the coarsest one never begins") { t.setRadii(10.0f, 40.0f, 25.0f); }
        t.lookFrom({sourceAt(50.0f, 50.0f)});
        CHECK(t.ground().twice == 0);
        CHECK(t.ground().missing == 0);
    }

    TEST_CASE("VK-1955: a camera that moves to and fro at the seam of two tiers loads nothing again")
    {
        ThreeTiers t;
        const auto here = sourceAt(50.0f, 50.0f);
        const auto there = sourceAt(130.0f, 50.0f); // less than a sector
        t.lookFrom({here});
        CHECK_FALSE(t.lookFrom({there}).empty());
        t.lookFrom({here});
        for (int i = 0; i < 3; ++i)
        {
            CAPTURE(i);
            CHECK(t.lookFrom({there}).empty());
            CHECK(t.lookFrom({here}).empty());
        }
    }

    TEST_CASE("VK-1594: pulling back hands a cell off from tier 0 to tier 1")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;

        world::HLODConfig hlod;
        hlod.enabled = true;
        hlod.tiers = {
            {0, 1, 10.0f, 0.10f},
            {1, 2, 20.0f, 0.03f}};
        streamer.setConfig(makeStreamConfig(), hlod);

        // Tier-1 cell (3,0) centres at x=700. Standing near it, tier 1 must not own it.
        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE_FALSE(streamer.getLoadedProxies().contains(world::HLODCellCoord(3, 0, 1)));

        // Retreat far enough that cell (3,0) falls into tier 1's annulus (>1000 away).
        sources[0] = sourceAt(-500.0f, 50.0f); // distance to x=700 is 1200
        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK(hasAction(actions, {3, 0, 1}, true));
        CHECK(streamer.getLoadedProxies().contains(world::HLODCellCoord(3, 0, 1)));
    }

    TEST_CASE("VK-1594: a proxy the camera moves inside of is released")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;
        streamer.setConfig(makeStreamConfig(), singleTierConfig(1, 10.0f));

        // Cell (7,0) centres at x=750; from x=50 that is 700, inside the [500,1000] band.
        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);
        REQUIRE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));

        // Walk onto the cell: distance 50, well inside the inner hysteresis edge (400).
        // Before VK-1594 this proxy stayed resident forever - it left wantLoaded but the unload
        // test only ever asked whether it was beyond the OUTER radius.
        sources[0] = sourceAt(700.0f, 50.0f);
        actions.clear();
        streamer.update(sources, manager, makeSectorConfig(), actions);
        CHECK(hasAction(actions, {7, 0, 0}, false));
        CHECK_FALSE(streamer.getLoadedProxies().contains(world::HLODCellCoord(7, 0, 0)));
    }

    TEST_CASE("VK-1594: the order of the tiers in the file does not matter")
    {
        world::WorldSectorManager manager(makeSectorConfig());
        world::HLODStreamer streamer;

        // Same two tiers as above but listed coarse-first, as a hand-edited .vfworld might.
        world::HLODConfig hlod;
        hlod.enabled = true;
        hlod.tiers = {
            {1, 2, 20.0f, 0.03f},
            {0, 1, 10.0f, 0.10f}};
        streamer.setConfig(makeStreamConfig(), hlod);

        std::vector<world::StreamingSource> sources{sourceAt(50.0f, 50.0f)};
        std::vector<world::HLODStreamingAction> actions;
        streamer.update(sources, manager, makeSectorConfig(), actions);

        // Identical outcome to the sorted listing: tier 1 still starts where tier 0 ends.
        CHECK(hasAction(actions, {7, 0, 0}, true));
        CHECK_FALSE(hasAction(actions, {3, 0, 1}, true));
        CHECK(hasAction(actions, {7, 0, 1}, true));
    }
}
