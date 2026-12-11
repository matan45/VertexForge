#include <doctest.h>
#include "impl/ai/EQSOverlayPlan.hpp"
#include "impl/ai/EQSServiceImpl.hpp"
#include "providers/ai/IEQSProvider.hpp"
#include "providers/render/DebugDrawBudget.hpp"
#include "events/EventDispatcher.hpp"
#include "events/ai/EQSEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/project/ResourceEvents.hpp"
#include "events/render/DebugDrawEvents.hpp"
#include "eqs/EQSQuerySpec.hpp"

#include <glm/glm.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

// ============================================================
// VK-1660: EQSServiceImpl - the EQS events over the provider, the EQS frame task (queries only while
// simulating), the debug overlay, template invalidation on save and the template listing.
// VK-1806: the overlay draws the best marker first and marks the candidates of a large run with crosses,
// so a run at the candidate cap stays inside the debug-draw budget (EQSOverlayPlan.hpp).
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    fs::path serviceRoot()
    {
        return fs::temp_directory_path() / "vf_eqs_service_tests";
    }

    void writeAll(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << text;
    }

    struct FakeEQSProvider : services::IEQSProvider
    {
        int updateCalls = 0;
        float lastBudget = 0.0f;
        int releaseAllCalls = 0;
        std::vector<std::string> submitted;
        std::vector<uint64_t> released;
        std::vector<std::string> invalidated;
        std::vector<std::string> looked;
        eqs::EQSQueryHandle nextHandle{7};

        eqs::EQSQueryHandle submitQuery(const std::string& queryName, const eqs::EQSContext&) override
        {
            submitted.push_back(queryName);
            return nextHandle;
        }

        eqs::EQSResult getResult(eqs::EQSQueryHandle handle) const override
        {
            eqs::EQSResult result;
            result.status = handle == nextHandle ? eqs::EQSQueryStatus::Completed : eqs::EQSQueryStatus::Failed;
            return result;
        }

        void releaseQuery(eqs::EQSQueryHandle handle) override { released.push_back(handle.id); }
        void releaseAll() override { ++releaseAllCalls; }

        void update(float budgetMs) override
        {
            ++updateCalls;
            lastBudget = budgetMs;
        }

        eqs::EQSDebugResult runQueryNow(const std::string& queryName, const eqs::EQSContext&) override
        {
            eqs::EQSDebugResult debug;
            debug.result.status = eqs::EQSQueryStatus::Completed;
            debug.testNames = {queryName};
            return debug;
        }

        services::EQSQueryInfo lookupQuery(const std::string& queryName) override
        {
            looked.push_back(queryName);
            services::EQSQueryInfo info;
            info.name = queryName;
            info.exists = true;
            info.valid = true;
            return info;
        }

        void invalidateQuery(const std::string& queryName) override { invalidated.push_back(queryName); }
    };

    using Budget = services::DebugDrawBudget;

    // Which debug-draw command arrived, in arrival order across both kinds.
    enum class Drawn : uint8_t
    {
        Sphere,
        Line
    };

    // A clean dispatcher and temp template folder per case; records the overlay's spheres and lines.
    struct ServiceFixture
    {
        FakeEQSProvider provider;
        services::EQSServiceImpl service{&provider, [] { return serviceRoot(); }};
        std::vector<events::debugdraw::DrawSphereCommand> spheres;
        std::vector<events::debugdraw::DrawLineCommand> lines;
        std::vector<Drawn> drawOrder;

        ServiceFixture()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            std::error_code ec;
            fs::remove_all(serviceRoot(), ec);
            fs::create_directories(serviceRoot(), ec);

            service.registerEventHandlers();
            dispatcher.registerCommandHandler<events::debugdraw::DrawSphereCommand>(
                [this](const events::debugdraw::DrawSphereCommand& cmd)
                {
                    spheres.push_back(cmd);
                    drawOrder.push_back(Drawn::Sphere);
                });
            dispatcher.registerCommandHandler<events::debugdraw::DrawLineCommand>(
                [this](const events::debugdraw::DrawLineCommand& cmd)
                {
                    lines.push_back(cmd);
                    drawOrder.push_back(Drawn::Line);
                });
        }

        ~ServiceFixture()
        {
            // The service unregisters its own handlers when it is destroyed, after this body.
            unregisterDebugDraw();
            std::error_code ec;
            fs::remove_all(serviceRoot(), ec);
        }

        ServiceFixture(const ServiceFixture&) = delete;
        ServiceFixture& operator=(const ServiceFixture&) = delete;

        // A binary without the debug-draw service (the handlers this fixture stands in for).
        static void unregisterDebugDraw()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.unregisterCommandHandler<events::debugdraw::DrawSphereCommand>();
            dispatcher.unregisterCommandHandler<events::debugdraw::DrawLineCommand>();
        }

        void clearDrawn()
        {
            spheres.clear();
            lines.clear();
            drawOrder.clear();
        }

        // Line-list vertices the recorded commands cost the debug-draw budget.
        size_t drawnVertices() const
        {
            return spheres.size() * Budget::kVerticesPerSphere + lines.size() * Budget::kVerticesPerLine;
        }

        static void show(const eqs::EQSDebugResult& run, float seconds)
        {
            events::ai::ShowEQSDebugCommand command;
            command.result = run;
            command.seconds = seconds;
            events::EventDispatcher::instance().execute(command);
        }

        static void showOverlay(float seconds)
        {
            eqs::EQSDebugResult run;
            run.result.status = eqs::EQSQueryStatus::Completed;
            eqs::EQSCandidate best;
            best.position = glm::vec3(1.0f, 0.0f, 0.0f);
            best.totalScore = 1.0f;
            run.result.candidates.push_back(best);

            eqs::EQSDebugCandidate kept;
            kept.position = glm::vec3(1.0f, 0.0f, 0.0f);
            kept.total = 1.0f;
            eqs::EQSDebugCandidate dropped;
            dropped.position = glm::vec3(2.0f, 0.0f, 0.0f);
            dropped.filteredByTest = 0;
            run.candidates = {kept, dropped};
            run.testNames = {"OnNavMesh"};

            show(run, seconds);
        }

        // A completed run of `count` candidates on a 0.5 m grid, 32 per row (small coordinates, so the float
        // math of the markers stays comparable). Even candidates are kept with a total that falls from 1,
        // odd ones are dropped by the first test; candidate 0 is the best result. Two runs of different
        // sizes share their leading candidates and their best total.
        static eqs::EQSDebugResult gridRun(size_t count)
        {
            eqs::EQSDebugResult run;
            run.result.status = eqs::EQSQueryStatus::Completed;
            run.testNames = {"OnNavMesh"};
            run.candidates.reserve(count);
            for (size_t i = 0; i < count; ++i)
            {
                eqs::EQSDebugCandidate candidate;
                candidate.position = glm::vec3(static_cast<float>(i % 32) * 0.5f, 0.0f,
                                               static_cast<float>(i / 32) * 0.5f);
                if (i % 2 == 1)
                    candidate.filteredByTest = 0;
                else
                    candidate.total = 1.0f / static_cast<float>(i + 1);
                run.candidates.push_back(candidate);
            }

            if (!run.candidates.empty())
            {
                eqs::EQSCandidate best;
                best.position = run.candidates.front().position;
                best.totalScore = run.candidates.front().total;
                run.result.candidates.push_back(best);
            }
            return run;
        }

        static void publishSaved(const fs::path& path)
        {
            events::resource::AssetSavedNotification notification;
            notification.filePath = path.string();
            events::EventDispatcher::instance().publish(notification);
        }

        static void publishMode(services::EditorMode previous, services::EditorMode current)
        {
            events::editor::EditorModeChangedNotification notification;
            notification.previousMode = previous;
            notification.currentMode = current;
            events::EventDispatcher::instance().publish(notification);
        }
    };
}

TEST_SUITE("EQSService")
{
    TEST_CASE_FIXTURE(ServiceFixture, "queued queries run only while simulating, within the frame budget")
    {
        service.update(0.016f, false);
        CHECK(provider.updateCalls == 0);

        service.update(0.016f, true);
        CHECK(provider.updateCalls == 1);
        CHECK(provider.lastBudget == doctest::Approx(services::EQSServiceImpl::kFrameBudgetMs));
    }

    TEST_CASE_FIXTURE(ServiceFixture, "the debug overlay draws a run in Edit mode until it expires")
    {
        showOverlay(1.0f);

        service.update(0.5f, false);
        // VK-1806: the best marker first, then the candidates in their order (kept, dropped).
        REQUIRE(spheres.size() == 3);
        CHECK(lines.empty()); // a small overlay marks every candidate with a sphere
        CHECK(spheres[0].radius > spheres[1].radius); // the best one largest
        CHECK(spheres[1].radius > spheres[2].radius); // kept larger than dropped
        CHECK(spheres[1].center.x == doctest::Approx(1.0f)); // the kept candidate
        CHECK(spheres[2].center.x == doctest::Approx(2.0f)); // the dropped candidate
        CHECK(provider.updateCalls == 0);

        clearDrawn();
        service.update(0.6f, false); // 1.1 s in total: expired
        CHECK(spheres.empty());
        service.update(0.1f, false);
        CHECK(spheres.empty());
        CHECK(lines.empty());
    }

    TEST_CASE("the overlay plan: spheres while they fit half the debug-draw budget, crosses beyond")
    {
        using services::EQSOverlayMarker;
        using services::planEQSOverlayMarker;

        CHECK(planEQSOverlayMarker(0) == EQSOverlayMarker::Sphere);
        CHECK(planEQSOverlayMarker(340) == EQSOverlayMarker::Sphere);
        CHECK(planEQSOverlayMarker(341) == EQSOverlayMarker::Cross);
        CHECK(planEQSOverlayMarker(eqs::kMaxCandidates) == EQSOverlayMarker::Cross);

        // The boundary is where the candidates plus the best marker, all as spheres, stop fitting the share.
        CHECK(services::kEQSOverlayVertexShare == Budget::kMaxLineVertices / 2);
        CHECK(size_t{340 + 1} * Budget::kVerticesPerSphere <= services::kEQSOverlayVertexShare);
        CHECK(size_t{341 + 1} * Budget::kVerticesPerSphere > services::kEQSOverlayVertexShare);

        // No candidate count wraps the plan's arithmetic.
        CHECK(planEQSOverlayMarker(std::numeric_limits<size_t>::max()) == EQSOverlayMarker::Cross);

        // A run at the candidate cap, as crosses plus the best sphere, fits the overlay's share.
        CHECK(size_t{eqs::kMaxCandidates} * Budget::kVerticesPerCross + Budget::kVerticesPerSphere
              <= services::kEQSOverlayVertexShare);
    }

    TEST_CASE_FIXTURE(ServiceFixture, "the overlay switches from spheres to crosses exactly at the plan's boundary")
    {
        show(gridRun(340), 5.0f);
        service.update(0.1f, false);
        CHECK(spheres.size() == 341); // every candidate and the best marker
        CHECK(lines.empty());
        CHECK(drawnVertices() <= services::kEQSOverlayVertexShare);

        clearDrawn();
        show(gridRun(341), 5.0f);
        service.update(0.1f, false);
        CHECK(spheres.size() == 1); // the best marker only
        CHECK(lines.size() == 341 * Budget::kCrossLines);
    }

    TEST_CASE_FIXTURE(ServiceFixture, "an overlay at the candidate cap keeps its best sphere and stays inside the budget")
    {
        // What each leading candidate looks like as a sphere, from a small run that shares them.
        constexpr size_t leading = 4;
        show(gridRun(leading), 5.0f);
        service.update(0.1f, false);
        REQUIRE(spheres.size() == leading + 1);
        CHECK(lines.empty());
        const std::vector<events::debugdraw::DrawSphereCommand> asSpheres(spheres.begin() + 1, spheres.end());
        CHECK(asSpheres[0].radius > asSpheres[1].radius); // kept, then dropped
        clearDrawn();

        const size_t count = eqs::kMaxCandidates;
        const eqs::EQSDebugResult run = gridRun(count);
        show(run, 5.0f);
        service.update(0.1f, false);

        // The best marker is the one sphere, and the first thing drawn: when the budget is full it is what
        // comes later that is dropped.
        REQUIRE(spheres.size() == 1);
        REQUIRE(lines.size() == count * Budget::kCrossLines);
        REQUIRE(drawOrder.size() == spheres.size() + lines.size());
        CHECK(drawOrder.front() == Drawn::Sphere);
        CHECK(spheres[0].center.x == doctest::Approx(run.result.getBestPosition().x));
        CHECK(spheres[0].center.z == doctest::Approx(run.result.getBestPosition().z));

        CHECK(drawnVertices() == 6336); // 1024 * 6 + 192; as spheres it was 1025 * 192 = 196800
        CHECK(drawnVertices() <= Budget::kMaxLineVertices);
        CHECK(drawnVertices() <= services::kEQSOverlayVertexShare);

        // Every candidate, in order: one segment per axis (X, Y, Z), all through one point above it.
        size_t malformed = 0;
        for (size_t i = 0; i < count; ++i)
        {
            const glm::vec3 position = run.candidates[i].position;
            for (int axis = 0; axis < 3; ++axis)
            {
                const auto& line = lines[i * Budget::kCrossLines + static_cast<size_t>(axis)];
                const glm::vec3 delta = line.end - line.start;
                const glm::vec3 middle = (line.start + line.end) * 0.5f;

                bool wellFormed = delta[axis] > 0.0f;
                for (int other = 0; other < 3; ++other)
                {
                    if (other != axis)
                        wellFormed = wellFormed && std::abs(delta[other]) < 1.0e-6f;
                }
                wellFormed = wellFormed && std::abs(middle.x - position.x) < 1.0e-4f
                             && std::abs(middle.z - position.z) < 1.0e-4f && middle.y > position.y;
                if (!wellFormed)
                    ++malformed;
            }
        }
        CHECK(malformed == 0);

        // A cross has its sphere's centre and colour, and reaches as far as the sphere's radius.
        for (size_t i = 0; i < leading; ++i)
        {
            CAPTURE(i);
            const auto& sphere = asSpheres[i];
            for (size_t axis = 0; axis < Budget::kCrossLines; ++axis)
            {
                CAPTURE(axis);
                const auto& line = lines[i * Budget::kCrossLines + axis];
                const glm::vec3 middle = (line.start + line.end) * 0.5f;
                CHECK(glm::length(line.end - line.start) * 0.5f == doctest::Approx(sphere.radius).epsilon(0.001));
                CHECK(middle.x == doctest::Approx(sphere.center.x).epsilon(0.001));
                CHECK(middle.y == doctest::Approx(sphere.center.y).epsilon(0.001));
                CHECK(middle.z == doctest::Approx(sphere.center.z).epsilon(0.001));
                CHECK(glm::all(glm::equal(line.color, sphere.color)));
            }
        }
        // The best marker reaches further than the longest cross arm (a kept candidate's).
        CHECK(spheres[0].radius > asSpheres[0].radius);
    }

    TEST_CASE_FIXTURE(ServiceFixture, "an overlay with no debug-draw handler switches itself off instead of throwing")
    {
        unregisterDebugDraw();

        SUBCASE("a small overlay: the first sphere has no handler")
        {
            showOverlay(5.0f);
        }
        SUBCASE("a large overlay without a result: the first cross segment has no handler")
        {
            eqs::EQSDebugResult run = gridRun(eqs::kMaxCandidates);
            run.result.candidates.clear();
            show(run, 5.0f);
        }

        CHECK_NOTHROW(service.update(0.1f, false));
        CHECK_NOTHROW(service.update(0.1f, true));
        CHECK(provider.updateCalls == 1);
    }

    TEST_CASE_FIXTURE(ServiceFixture, "saving a template drops its cached copy; other saves do not")
    {
        publishSaved(serviceRoot() / "Cover.vfEQSQuery");
        publishSaved(serviceRoot() / "Flank.VFEQSQUERY");
        publishSaved(serviceRoot() / "Guard.vfBehaviorTree");

        CHECK(provider.invalidated == std::vector<std::string>{"Cover", "Flank"});
    }

    TEST_CASE_FIXTURE(ServiceFixture, "leaving Play releases every query; entering it does not")
    {
        publishMode(services::EditorMode::Edit, services::EditorMode::Play);
        CHECK(provider.releaseAllCalls == 0);

        publishMode(services::EditorMode::Play, services::EditorMode::Edit);
        CHECK(provider.releaseAllCalls == 1);
    }

    TEST_CASE_FIXTURE(ServiceFixture, "ListEQSQueriesQuery lists the folder's valid template names, sorted")
    {
        writeAll(serviceRoot() / "Zeta.vfEQSQuery", "{}");
        writeAll(serviceRoot() / "alpha.vfeqsquery", "{}");
        writeAll(serviceRoot() / "9Bad.vfEQSQuery", "{}");
        writeAll(serviceRoot() / "Notes.txt", "x");
        std::error_code ec;
        fs::create_directories(serviceRoot() / "Folder.vfEQSQuery", ec); // a directory, not a template

        const auto infos = events::EventDispatcher::instance().query(events::ai::ListEQSQueriesQuery{});
        REQUIRE(infos.size() == 2);
        CHECK(infos[0].name == "Zeta"); // std::string order: upper case before lower case
        CHECK(infos[1].name == "alpha");
        CHECK(provider.looked == std::vector<std::string>{"Zeta", "alpha"});
    }

    TEST_CASE_FIXTURE(ServiceFixture, "a missing template folder lists nothing")
    {
        std::error_code ec;
        fs::remove_all(serviceRoot(), ec);
        CHECK(events::EventDispatcher::instance().query(events::ai::ListEQSQueriesQuery{}).empty());
        CHECK(provider.looked.empty());
    }

    TEST_CASE_FIXTURE(ServiceFixture, "submit, result, cancel, run-now and info reach the provider")
    {
        auto& dispatcher = events::EventDispatcher::instance();

        events::ai::SubmitEQSQueryCommand submit;
        submit.queryName = "NearestEnemy";
        const eqs::EQSQueryHandle handle = dispatcher.execute(submit);
        CHECK(handle == provider.nextHandle);
        CHECK(provider.submitted == std::vector<std::string>{"NearestEnemy"});

        events::ai::GetEQSQueryResultQuery get;
        get.handle = handle;
        CHECK(dispatcher.query(get).status == eqs::EQSQueryStatus::Completed);

        events::ai::CancelEQSQueryCommand cancel;
        cancel.handle = handle;
        dispatcher.execute(cancel);
        CHECK(provider.released == std::vector<uint64_t>{handle.id});

        events::ai::RunEQSQueryNowQuery run;
        run.queryName = "Cover";
        CHECK(dispatcher.query(run).testNames == std::vector<std::string>{"Cover"});

        events::ai::GetEQSQueryInfoQuery info;
        info.queryName = "Cover";
        CHECK(dispatcher.query(info).name == "Cover");
    }
}
