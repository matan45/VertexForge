#include <doctest.h>

#include <impl/threading/FrameTaskPlan.hpp>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

// VK-1822..1826: checkFrameTaskPlan is the check FrameTaskGraph::compile() runs before it builds anything. Every task
// states how it touches the EnTT registry (no locking), and a Structural task (it may create or destroy entities, or
// runs scripts / plugins / editor UI) must be ordered, by a path either way, with every other task that touches the
// registry. VK-1820 (scene update beside the RTSGameplay fog), VK-1822 (Destruction with no edges), VK-1823
// (Plugins beside the gameplay chain) and VK-1824 (WorldSector beside the workers) were all this mistake. The same
// check refuses duplicate task names and unknown dependency names, which used to be silent (VK-1826).

namespace
{
    using services::FrameTaskDecl;
    using services::FrameTaskDependency;
    using services::FrameTaskFinding;
    using services::FrameTaskPlanResult;
    using services::RegistryAccess;
    using Kind = services::FrameTaskFinding::Kind;

    constexpr RegistryAccess None = RegistryAccess::None;
    constexpr RegistryAccess Shared = RegistryAccess::Shared;
    constexpr RegistryAccess Structural = RegistryAccess::Structural;

    struct Plan
    {
        std::vector<FrameTaskDecl> tasks;
        std::vector<std::string> stages;
        std::vector<FrameTaskDependency> dependencies;

        Plan& task(std::string name, RegistryAccess access)
        {
            tasks.push_back({std::move(name), access, false});
            return *this;
        }

        Plan& handoff(std::string name)
        {
            tasks.push_back({std::move(name), Structural, true});
            return *this;
        }

        Plan& stage(std::string name)
        {
            stages.push_back(std::move(name));
            return *this;
        }

        Plan& dep(std::string dependent, std::string dependency)
        {
            dependencies.push_back({std::move(dependent), std::move(dependency)});
            return *this;
        }

        FrameTaskPlanResult check() const
        {
            return services::checkFrameTaskPlan(tasks, stages, dependencies);
        }
    };

    size_t countKind(const FrameTaskPlanResult& result, Kind kind)
    {
        return static_cast<size_t>(std::count_if(result.findings.begin(), result.findings.end(),
                                                 [kind](const FrameTaskFinding& f) { return f.kind == kind; }));
    }

    bool hasFinding(const FrameTaskPlanResult& result, Kind kind, const std::string& task, const std::string& other)
    {
        return std::any_of(result.findings.begin(), result.findings.end(), [&](const FrameTaskFinding& f) {
            return f.kind == kind && f.task == task && f.other == other;
        });
    }

    // Every finding as text, for failure messages.
    std::string described(const FrameTaskPlanResult& result)
    {
        std::string text;
        for (const auto& finding : result.findings)
            text += "\n  " + services::describeFinding(finding);
        return text;
    }

    std::string taskName(int index)
    {
        return "T" + std::to_string(index);
    }
}

TEST_SUITE("FrameTaskPlan")
{
    TEST_CASE("a Structural task unordered with a task that touches the registry is refused, naming both")
    {
        SUBCASE("Structural registered first")
        {
            const auto result = Plan{}.task("Spawner", Structural).task("Reader", Shared).check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            REQUIRE(result.findings.size() == 1);
            CHECK(result.findings[0].kind == Kind::UnorderedRegistryAccess);
            CHECK(result.findings[0].task == "Spawner");
            CHECK(result.findings[0].other == "Reader");
            CHECK(result.findings[0].isError());
            CHECK(result.edges.empty());
        }

        SUBCASE("Shared registered first: the finding still names the Structural task first")
        {
            const auto result = Plan{}.task("Reader", Shared).task("Spawner", Structural).check();
            INFO(described(result));
            CHECK(hasFinding(result, Kind::UnorderedRegistryAccess, "Spawner", "Reader"));
            CHECK(result.findings.size() == 1);
        }

        SUBCASE("two Structural tasks")
        {
            const auto result = Plan{}.task("A", Structural).task("B", Structural).check();
            INFO(described(result));
            CHECK(hasFinding(result, Kind::UnorderedRegistryAccess, "A", "B"));
            CHECK(result.findings.size() == 1);
        }
    }

    TEST_CASE("a path either way orders two tasks, also through a task that never touches the registry")
    {
        SUBCASE("the Shared task after the Structural one")
        {
            const auto result = Plan{}.task("Spawner", Structural).task("Reader", Shared).dep("Reader", "Spawner").check();
            INFO(described(result));
            CHECK(result.ok());
            CHECK(result.findings.empty());
            REQUIRE(result.edges.size() == 1);
            CHECK(result.edges[0].dependency == 0u);
            CHECK(result.edges[0].dependent == 1u);
        }

        SUBCASE("the Structural task after the Shared one")
        {
            const auto result = Plan{}.task("Spawner", Structural).task("Reader", Shared).dep("Spawner", "Reader").check();
            INFO(described(result));
            CHECK(result.ok());
            REQUIRE(result.edges.size() == 1);
            CHECK(result.edges[0].dependency == 1u);
            CHECK(result.edges[0].dependent == 0u);
        }

        SUBCASE("through a None task")
        {
            const auto result = Plan{}
                                    .task("Spawner", Structural)
                                    .task("Middle", None)
                                    .task("Reader", Shared)
                                    .dep("Middle", "Spawner")
                                    .dep("Reader", "Middle")
                                    .check();
            INFO(described(result));
            CHECK(result.ok());
            CHECK(result.edges.size() == 2);
        }
    }

    TEST_CASE("Shared beside Shared, and anything beside a task that never touches the registry, may overlap")
    {
        CHECK(Plan{}.task("A", Shared).task("B", Shared).check().ok());
        CHECK(Plan{}.task("A", Structural).task("B", None).check().ok());
        CHECK(Plan{}.task("A", Shared).task("B", None).check().ok());
        CHECK(Plan{}.task("A", None).task("B", None).check().ok());
    }

    TEST_CASE("the render handoff: it counts as Structural, has no dependents, and there is only one")
    {
        SUBCASE("every task that touches the registry runs before it")
        {
            const auto result = Plan{}
                                    .task("Draw", Structural)
                                    .task("Audio", Shared)
                                    .task("Idle", None)
                                    .handoff("Render")
                                    .dep("Audio", "Draw")
                                    .dep("Render", "Audio")
                                    .check();
            INFO(described(result));
            CHECK(result.ok());
        }

        SUBCASE("a Shared task beside it is refused (it would run beside the render thread)")
        {
            const auto result = Plan{}.task("Audio", Shared).handoff("Render").check();
            INFO(described(result));
            CHECK(hasFinding(result, Kind::RenderHandoffUnordered, "Render", "Audio"));
            CHECK(result.findings.size() == 1);
        }

        SUBCASE("a dependent is refused, even one that never touches the registry")
        {
            const auto result = Plan{}
                                    .task("Draw", Structural)
                                    .handoff("Render")
                                    .task("After", None)
                                    .dep("Render", "Draw")
                                    .dep("After", "Render")
                                    .check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::RenderHandoffHasDependents, "Render", "After"));
            CHECK(result.edges.empty());
        }

        SUBCASE("a second handoff is refused")
        {
            const auto result = Plan{}.handoff("Render").handoff("Present").check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::SecondRenderHandoff, "Present", "Render"));
        }
    }

    TEST_CASE("VK-1826: a duplicate task name, an unknown name, a self-dependency and a cycle are errors")
    {
        SUBCASE("duplicate task name")
        {
            const auto result = Plan{}.task("A", None).task("A", None).check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::DuplicateTask, "A", ""));
            CHECK(result.edges.empty());
        }

        SUBCASE("unknown dependent")
        {
            const auto result = Plan{}.task("A", None).dep("Typo", "A").check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::UnknownTask, "Typo", "'Typo' -> 'A'"));
        }

        SUBCASE("unknown dependency")
        {
            const auto result = Plan{}.task("A", None).dep("A", "Typo").check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::UnknownTask, "Typo", "'A' -> 'Typo'"));
        }

        SUBCASE("self-dependency")
        {
            const auto result = Plan{}.task("A", None).dep("A", "A").check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::SelfDependency, "A", "'A' -> 'A'"));
        }

        SUBCASE("cycle: the finding names the tasks that could not be ordered")
        {
            const auto result = Plan{}
                                    .task("A", None)
                                    .task("B", None)
                                    .task("C", None)
                                    .task("Free", None)
                                    .dep("B", "A")
                                    .dep("C", "B")
                                    .dep("A", "C")
                                    .check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            REQUIRE(countKind(result, Kind::Cycle) == 1);
            const auto cycle = std::find_if(result.findings.begin(), result.findings.end(),
                                            [](const FrameTaskFinding& f) { return f.kind == Kind::Cycle; });
            REQUIRE(cycle != result.findings.end());
            CHECK(cycle->other.find("'A'") != std::string::npos);
            CHECK(cycle->other.find("'B'") != std::string::npos);
            CHECK(cycle->other.find("'C'") != std::string::npos);
            CHECK(cycle->other.find("'Free'") == std::string::npos);
        }
    }

    TEST_CASE("exclusive stages: a dependency naming one is a dropped warning; a shared name is an error")
    {
        SUBCASE("task after a stage")
        {
            const auto result = Plan{}.stage("Scene").task("A", Structural).dep("A", "Scene").check();
            INFO(described(result));
            CHECK(result.ok());
            REQUIRE(result.findings.size() == 1);
            CHECK(result.findings[0].kind == Kind::DependencyOnStage);
            CHECK(result.findings[0].task == "Scene");
            CHECK_FALSE(result.findings[0].isError());
            CHECK(result.edges.empty());
        }

        SUBCASE("stage after a task")
        {
            const auto result = Plan{}.stage("Scene").task("A", Structural).dep("Scene", "A").check();
            INFO(described(result));
            CHECK(result.ok());
            CHECK(hasFinding(result, Kind::DependencyOnStage, "Scene", "'Scene' -> 'A'"));
        }

        SUBCASE("an unknown name beside a stage is still an error")
        {
            const auto result = Plan{}.stage("Scene").task("A", None).dep("Typo", "Scene").check();
            INFO(described(result));
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::UnknownTask, "Typo", "'Typo' -> 'Scene'"));
            CHECK(countKind(result, Kind::DependencyOnStage) == 0);
        }

        SUBCASE("a stage named like a task")
        {
            const auto result = Plan{}.stage("Scene").task("Scene", None).check();
            CHECK_FALSE(result.ok());
            CHECK(hasFinding(result, Kind::StageNameClash, "Scene", ""));
        }

        SUBCASE("two stages with one name")
        {
            const auto result = Plan{}.stage("Scene").stage("Scene").task("A", None).check();
            CHECK_FALSE(result.ok());
            CHECK(countKind(result, Kind::StageNameClash) == 1);
        }
    }

    TEST_CASE("a repeated dependency is kept once")
    {
        const auto result = Plan{}.task("A", Structural).task("B", Shared).dep("B", "A").dep("B", "A").check();
        CHECK(result.ok());
        CHECK(result.edges.size() == 1);
    }

    TEST_CASE("findings come out in registration order")
    {
        const auto result = Plan{}.task("S1", Structural).task("S2", Structural).task("R", Shared).check();
        INFO(described(result));
        REQUIRE(result.findings.size() == 3);
        CHECK(result.findings[0].task == "S1");
        CHECK(result.findings[0].other == "S2");
        CHECK(result.findings[1].task == "S1");
        CHECK(result.findings[1].other == "R");
        CHECK(result.findings[2].task == "S2");
        CHECK(result.findings[2].other == "R");
    }

    TEST_CASE("reachability spans more than one 64-bit word")
    {
        constexpr int chain = 130;
        Plan plan;
        for (int i = 0; i < chain; ++i)
        {
            plan.task(taskName(i), Structural);
            if (i > 0)
                plan.dep(taskName(i), taskName(i - 1));
        }

        SUBCASE("a reader after the last task is ordered with all 130")
        {
            plan.task("Reader", Shared).dep("Reader", taskName(chain - 1));
            const auto result = plan.check();
            INFO(described(result));
            CHECK(result.ok());
        }

        SUBCASE("a reader after T64 is unordered with T65..T129")
        {
            plan.task("Reader", Shared).dep("Reader", taskName(64));
            const auto result = plan.check();
            CHECK(countKind(result, Kind::UnorderedRegistryAccess) == 65);
            CHECK(hasFinding(result, Kind::UnorderedRegistryAccess, taskName(65), "Reader"));
            CHECK(hasFinding(result, Kind::UnorderedRegistryAccess, taskName(129), "Reader"));
            CHECK_FALSE(hasFinding(result, Kind::UnorderedRegistryAccess, taskName(64), "Reader"));
            CHECK_FALSE(hasFinding(result, Kind::UnorderedRegistryAccess, taskName(0), "Reader"));
        }
    }

    TEST_CASE("the race shapes the frame graphs had are refused, and their fixes pass")
    {
        SUBCASE("VK-1823: Plugins beside the gameplay chain")
        {
            Plan plan;
            plan.task("Input", Structural)
                .task("Scripts", Structural)
                .task("Plugins", Structural)
                .task("Transforms", Structural)
                .dep("Scripts", "Input")
                .dep("Transforms", "Scripts")
                .dep("Transforms", "Plugins");
            const auto refused = plan.check();
            INFO(described(refused));
            CHECK(hasFinding(refused, Kind::UnorderedRegistryAccess, "Input", "Plugins"));
            CHECK(hasFinding(refused, Kind::UnorderedRegistryAccess, "Scripts", "Plugins"));
            CHECK(refused.findings.size() == 2);

            plan.dep("Plugins", "Scripts");
            CHECK(plan.check().ok());
        }

        SUBCASE("VK-1822: Destruction with no edges, beside the render handoff")
        {
            Plan plan;
            plan.task("Scripts", Structural).task("Destruction", Structural).handoff("Render").dep("Render", "Scripts");
            const auto refused = plan.check();
            INFO(described(refused));
            CHECK(hasFinding(refused, Kind::UnorderedRegistryAccess, "Scripts", "Destruction"));
            CHECK(hasFinding(refused, Kind::RenderHandoffUnordered, "Render", "Destruction"));

            plan.dep("Destruction", "Scripts").dep("Render", "Destruction");
            CHECK(plan.check().ok());
        }

        SUBCASE("Runtime Ocean as a leaf beside PostUpdate and the render handoff")
        {
            Plan plan;
            plan.task("Weather", Structural)
                .task("Ocean", Shared)
                .task("PostUpdate", Structural)
                .handoff("Render")
                .dep("Ocean", "Weather")
                .dep("PostUpdate", "Weather")
                .dep("Render", "PostUpdate");
            const auto refused = plan.check();
            INFO(described(refused));
            CHECK(hasFinding(refused, Kind::UnorderedRegistryAccess, "PostUpdate", "Ocean"));
            CHECK(hasFinding(refused, Kind::RenderHandoffUnordered, "Render", "Ocean"));

            plan.dep("PostUpdate", "Ocean");
            CHECK(plan.check().ok());
        }

        SUBCASE("Runtime AudioListener beside Plugins")
        {
            Plan plan;
            plan.task("Scripts", Structural)
                .task("AudioListener", Shared)
                .task("Plugins", Structural)
                .dep("AudioListener", "Scripts")
                .dep("Plugins", "Scripts");
            const auto refused = plan.check();
            INFO(described(refused));
            CHECK(hasFinding(refused, Kind::UnorderedRegistryAccess, "Plugins", "AudioListener"));

            plan.dep("AudioListener", "Plugins");
            CHECK(plan.check().ok());
        }
    }

    TEST_CASE("describeFinding names the tasks involved")
    {
        const FrameTaskFinding unordered{Kind::UnorderedRegistryAccess, "Spawner", "Reader"};
        const std::string text = services::describeFinding(unordered);
        CHECK(text.find("'Spawner'") != std::string::npos);
        CHECK(text.find("'Reader'") != std::string::npos);

        const FrameTaskFinding unknown{Kind::UnknownTask, "Typo", "'Typo' -> 'A'"};
        CHECK(services::describeFinding(unknown).find("'Typo' -> 'A'") != std::string::npos);

        const FrameTaskFinding stage{Kind::DependencyOnStage, "Scene", "'A' -> 'Scene'"};
        CHECK(services::describeFinding(stage).find("'Scene'") != std::string::npos);

        // A pair with the render handoff says what is wrong in render-thread terms, not "may create entities".
        const FrameTaskFinding handoff{Kind::RenderHandoffUnordered, "Render", "Audio"};
        const std::string handoffText = services::describeFinding(handoff);
        CHECK(handoffText.find("'Audio' touches the registry but does not run before the render handoff 'Render'") !=
              std::string::npos);
        CHECK(handoffText.find("may create or destroy entities") == std::string::npos);
    }
}
