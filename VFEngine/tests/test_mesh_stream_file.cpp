#include "test_import_fixture.hpp"
#include "test_repo_scan_helpers.hpp"

#include <render/mesh/MeshStreamManager.hpp>
#include <resource/MeshStreamHandle.hpp>

#include <algorithm>
#include <cctype>
#include <type_traits>

// VK-1934: the renderer kept the file of every mesh in the scene open. On exFAT and on some network drives a file that
// is open cannot be replaced, so no reimport worked there, and the C runtime opens 512 files at most. Now the queued
// requests and the running reads own the file, and it closes after the last read of the mesh.

using namespace import_fixture;

namespace
{
    using render::mesh::StreamingRequest;
    using render::mesh::StreamingResult;

    static_assert(std::is_same_v<decltype(StreamingRequest::file), std::shared_ptr<resource::MeshStreamHandle>>);
    static_assert(std::is_same_v<decltype(StreamingResult::file), std::shared_ptr<resource::MeshStreamHandle>>);
    static_assert(std::is_same_v<decltype(render::mesh::MeshStreamingState::file),
                                 std::weak_ptr<resource::MeshStreamHandle>>,
                  "a state lives as long as its mesh is in the scene and must not keep the file open");

    // Fails while anything else has the file open, whatever it shares.
    bool isOpenSomewhere(const std::string& path)
    {
        const HANDLE handle = CreateFileW(fs::path(path).c_str(), DELETE, 0, nullptr, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
            return false;
        }
        CHECK(GetLastError() == ERROR_SHARING_VIOLATION);
        return true;
    }

    std::string compact(std::string code)
    {
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text between two function heads of the comment-free, whitespace-free source.
    std::string between(const std::string& code, const std::string& from, const std::string& to)
    {
        const size_t begin = code.find(from);
        const size_t end = code.find(to, begin);
        REQUIRE(begin != std::string::npos);
        REQUIRE(end != std::string::npos);
        return code.substr(begin, end - begin);
    }
}

TEST_SUITE("MeshStreamFile")
{
    TEST_CASE("VK-1934: the file of a mesh closes with its last request")
    {
        const ImportFolder folder("VertexForge_VK1934_Closes");
        folder.put("tank.obj", triangleObj);
        const auto imported = folder.import({"tank.obj"});
        REQUIRE(imported.successCount == 1);
        const std::string mesh = imported.fileResults[0].outputPath;
        CHECK_FALSE(isOpenSomewhere(mesh));

        render::mesh::MeshStreamingState state;
        StreamingRequest coarsest;
        coarsest.file = resource::MeshStreamResource::openStream(mesh);
        REQUIRE((coarsest.file != nullptr));
        state.file = coarsest.file;
        CHECK(isOpenSomewhere(mesh));

        StreamingResult result;
        result.file = std::move(coarsest.file);
        REQUIRE(result.file->readLODLevel(0, render::mesh::COARSEST_LOD, result.vertices, result.indices));
        CHECK(isOpenSomewhere(mesh));

        std::vector<StreamingRequest> finer(render::mesh::COARSEST_LOD);
        for (StreamingRequest& request : finer)
            request.file = result.file;
        result.file.reset();
        while (!finer.empty())
        {
            CHECK_FALSE(state.file.expired());
            CHECK(isOpenSomewhere(mesh));
            finer.pop_back();
        }
        CHECK(state.file.expired());
        CHECK_FALSE(isOpenSomewhere(mesh));
    }

    TEST_CASE("VK-1934: the coarsest LODs are read first, then one mesh after the other")
    {
        std::vector<StreamingRequest> queue;
        for (const uint64_t generation : {2, 1})
        {
            for (uint32_t lod = 0; lod <= render::mesh::COARSEST_LOD; ++lod)
            {
                StreamingRequest request;
                request.generation = generation;
                request.lodLevel = lod;
                queue.push_back(request);
            }
        }

        std::ranges::sort(queue, [](const auto& a, const auto& b) { return a.isReadBefore(b); });
        std::string order;
        for (const StreamingRequest& request : queue)
            order += std::to_string(request.generation) + ":" + std::to_string(request.lodLevel) + " ";
        CHECK(order == "1:3 2:3 1:0 1:1 1:2 2:0 2:1 2:2 ");
        CHECK_FALSE(queue.front().isReadBefore(queue.front()));
    }

    TEST_CASE("VK-1985: a mesh whose meshlets found no room is tried again as a whole")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string code = compact(repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine" / "graphics" / "render" / "mesh" / "MeshStreamManager.cpp")));
        const std::string open = between(code, "::openMeshStream(conststd::string&", "::scheduleInitialLODs(conststd::string&");

        const size_t reserves = open.find("meshletBuffer->reserveMeshlets(");
        const size_t releases = open.find("mergedBuffer.freeMesh(meshPath);state.updatesUntilRetry=openRetryUpdates;return;");
        const size_t isOpen = open.find("state.headerParsed=true;"); // from here on it is never opened again
        REQUIRE(reserves != std::string::npos);
        REQUIRE(releases != std::string::npos);
        REQUIRE(isOpen != std::string::npos);
        CHECK(reserves < releases);
        CHECK(releases < isOpen);
        // Null also means that no submesh has meshlets. Waiting for those would never end.
        CHECK(open.find("elseif(std::ranges::any_of(header.submeshes,&resource::SubmeshStreamInfo::hasMeshletData))") <
              releases);
    }

    TEST_CASE("VK-1955: an HLOD proxy is uploaded with its meshlets, or not at all")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const auto source = [&](const char* file)
        {
            return compact(repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / file)));
        };
        const std::string add = between(source("graphics/render/mesh/MeshStreamManager.cpp"),
                                        "::registerInMemoryMesh(", "::releaseInMemoryMesh(");

        const size_t reserves = add.find("if(!meshletBuffer->reserveMeshlets(mesh.meshKey,header))");
        const size_t releases = add.find("mergedBuffer.freeMesh(mesh.meshKey);returnfalse;", reserves);
        const size_t stores = add.find("storeMeshletRanges(mesh.meshKey,header);", releases);
        const size_t uploads = add.find("meshletBuffer->uploadMeshletData(mesh.meshKey,", stores);
        CHECK(reserves != std::string::npos);
        CHECK(releases != std::string::npos);
        CHECK(stores != std::string::npos);
        CHECK(uploads != std::string::npos);
        CHECK(uploads < add.find("mergedBuffer.markLODReady("));

        // Only a LOD that was uploaded becomes ready, and its meshlets count from its own first vertex.
        CHECK(add.find("if(lodData.vertexCount==0||lodData.indexCount==0)continue;") < add.find("mergedBuffer.uploadLOD("));
        CHECK(add.find("*src.meshlets,loc->lods[lod].vertexOffset);") != std::string::npos);

        // test_hlod_source checks these two.
        CHECK(add.find("header=streamHeaderOf(mesh);") < reserves);
        CHECK(source("core/adapters/render/HLODMeshAdapter.cpp").find("mesh=viewHLODMesh(meshKey,data);") !=
              std::string::npos);
    }

    TEST_CASE("VK-1934: the streaming code lets go of the file")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string code = compact(repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine" / "graphics" / "render" / "mesh" / "MeshStreamManager.cpp")));

        const std::string open = between(code, "::openRequestedMeshes()", "::openMeshStream(");
        CHECK(open.find("if(openFiles>=maxOpenFiles)break;") < open.find("openMeshStream(path,state);"));

        // The requests of a released mesh hold its file: they go before the next read starts.
        const std::string update = between(code, "::update()", "::processStreamingQueue()");
        CHECK(update.find("dropReleasedRequests();") < update.find("processStreamingQueue();"));
        CHECK(between(code, "::dropReleasedRequests()", "::asyncReadLOD(")
                  .find("it->second.generation!=request.generation") != std::string::npos);

        // The shared state of a future keeps its lambda, so the file has to move out of it.
        CHECK(code.substr(code.find("::asyncReadLOD(StreamingRequest"))
                  .find("result.file=std::move(request.file);") != std::string::npos);

        // Without a finer LOD, a mesh whose coarsest LOD cannot be read stays invisible.
        CHECK(between(code, "::processPendingReads()", "::processPendingUploads()")
                  .find("if(result.lodLevel==COARSEST_LOD)queueHigherQualityLODs(result);") != std::string::npos);
    }
}
