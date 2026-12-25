#include "test_import_fixture.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

// VK-1901: nothing ever read the import's cancel flag, and it was one flag for the whole process, which the next
// import cleared. Now every import has a token of its own, tested between the steps of a file, and a cancelled file
// leaves the assets of its last import as they were.

using namespace import_fixture;
using controllers::Import;

TEST_SUITE("ImportCancel")
{
    TEST_CASE("VK-1901: an import cancelled before it starts writes nothing")
    {
        const ImportFolder folder("VertexForge_VK1901_Before");
        folder.put("a.tga", tga(0x20));
        folder.put("b.obj", triangleObj);
        folder.put("c.wav", wav(100));
        const auto before = folder.snapshot();

        const auto token = Import::createCancelToken();
        token->cancel();
        const auto result = folder.import({"a.tga", "b.obj", "c.wav"}, {}, nullptr, token);
        CHECK(result.successCount == 0);
        CHECK(result.failureCount == 0); // cancelled is not failed
        CHECK(result.cancelledCount == 3);
        REQUIRE(result.fileResults.size() == 3);
        for (const auto& file : result.fileResults)
        {
            CHECK(file.cancelled);
            CHECK_FALSE(file.success);
            CHECK(file.errorMessage == controllers::kImportCancelled);
        }
        CHECK(result.fileResults[1].sourcePath == (folder.dir / "b.obj").string());
        CHECK((folder.snapshot() == before));
    }

    TEST_CASE("VK-1901: a reimport cancelled between two meshes keeps both old ones, and the next one works")
    {
        const ImportFolder folder("VertexForge_VK1901_Between");
        folder.put("two.obj", twoMeshObj);
        REQUIRE(folder.import({"two.obj"}).successCount == 2);
        folder.put("two.obj", taller(twoMeshObj));
        const auto before = folder.snapshot();

        // The mesh pass is 0-70 % of the file: 14 % after reading it, 40 % after the first mesh.
        const auto token = Import::createCancelToken();
        std::atomic<bool> sawFirstMesh{false};
        const auto result = folder.import({"two.obj"}, {}, [&](std::string_view, uint32_t, uint32_t, float progress)
        {
            if (progress > 0.3f && progress < 0.6f)
            {
                sawFirstMesh = true;
                token->cancel();
            }
        }, token);
        CHECK(sawFirstMesh);
        CHECK(result.cancelledCount == 1);
        CHECK(result.successCount == 0);
        CHECK(result.failureCount == 0);
        CHECK((folder.snapshot() == before));

        const auto next = folder.import({"two.obj"});
        CHECK(next.successCount == 2);
        CHECK(next.cancelledCount == 0);
    }

    TEST_CASE("VK-1901: a cancel during the fracture keeps the mesh that was already finished from being swapped in")
    {
        const Options options{{"generateFractureData", true}, {"fractureFragmentCount", int32_t{6}},
                              {"fractureRandomSeed", int32_t{7}}};
        const ImportFolder folder("VertexForge_VK1901_Fracture");
        folder.put("cube.obj", cubeObj);
        REQUIRE(folder.import({"cube.obj"}, options).successCount == 2);
        folder.put("cube.obj", taller(cubeObj));
        const auto before = folder.snapshot();

        // The fracture reports less than the mesh before it did.
        const auto token = Import::createCancelToken();
        float highest = 0.0f;
        const auto result = folder.import({"cube.obj"}, options,
                                          [&](std::string_view, uint32_t, uint32_t, float progress)
        {
            if (progress < highest)
                token->cancel();
            highest = std::max(highest, progress);
        }, token);
        CHECK(token->isCancelled());
        CHECK(result.cancelledCount == 1);
        CHECK(result.successCount == 0);
        CHECK((folder.snapshot() == before));
    }

    TEST_CASE("VK-1901: requestCancel() stops the imports there are, never a later one")
    {
        const auto first = Import::createCancelToken();
        const auto second = Import::createCancelToken();
        Import::requestCancel();
        CHECK(first->isCancelled());
        CHECK(second->isCancelled());

        const auto later = Import::createCancelToken();
        CHECK_FALSE(later->isCancelled());
        CHECK(first->isCancelled()); // and a later one does not bring them back

        const ImportFolder folder("VertexForge_VK1901_Later");
        folder.put("a.tga", tga(0x20));
        CHECK(folder.import({"a.tga"}, {}, nullptr, later).successCount == 1);
        CHECK(folder.import({"a.tga"}).successCount == 1); // without a token it makes its own
        CHECK(folder.import({"a.tga"}, {}, nullptr, first).cancelledCount == 1);
    }

    TEST_CASE("VK-1901: requestCancel() reaches an import that was given no token")
    {
        const ImportFolder folder("VertexForge_VK1901_NoToken");
        folder.put("two.obj", twoMeshObj);
        const auto result = folder.import({"two.obj"}, {}, [](std::string_view, uint32_t, uint32_t, float progress)
        {
            if (progress > 0.3f && progress < 0.6f)
                Import::requestCancel();
        });
        CHECK(result.cancelledCount == 1);
        CHECK(result.fileResults.size() == 1);
        CHECK(folder.snapshot().size() == 1); // only the source
    }

    TEST_CASE("VK-1901: an importer that finished is not cancelled any more")
    {
        const auto token = Import::createCancelToken();
        const FakeImporterScope importer(true, token);
        const ImportFolder folder("VertexForge_VK1901_Finished");
        folder.put("thing.vftestfmt", "VFTESTFMT");
        const auto result = folder.import({"thing.vftestfmt"}, {}, nullptr, token);
        CHECK(token->isCancelled());
        CHECK(result.successCount == 1); // its file is written, so it must be registered
        CHECK(result.cancelledCount == 0);
    }

    // Each file was a job that waited for the LOD jobs it had submitted. With a file on every worker nobody was
    // left to run those.
    TEST_CASE("VK-1901: a batch with more files than workers finishes")
    {
        const auto folder = std::make_shared<ImportFolder>("VertexForge_VK1901_Many");
        std::vector<std::string> names;
        const unsigned count = std::max(4u, std::thread::hardware_concurrency()) * 2;
        for (unsigned i = 0; i < count; ++i)
        {
            names.push_back("part" + std::to_string(i) + ".obj");
            folder->put(names.back(), triangleObj);
        }

        std::packaged_task<controllers::ImportResult()> task([folder, names] { return folder->import(names); });
        auto finished = task.get_future();
        std::thread importing(std::move(task));
        if (finished.wait_for(std::chrono::minutes(2)) != std::future_status::ready)
        {
            importing.detach(); // a hang must fail the test, not the whole run
            FAIL("the import did not finish");
        }
        importing.join();

        const auto result = finished.get();
        CHECK(result.successCount == count);
        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == count);
        for (unsigned i = 0; i < count; ++i)
            CHECK(result.fileResults[i].sourcePath == (folder->dir / names[i]).string()); // in the order given
    }
}
