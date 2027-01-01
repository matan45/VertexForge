#include "MeshStreamManager.hpp"
#include "../gpudriven/scene/MergedMeshBuffer.hpp"
#include "../gpudriven/scene/MeshletBuffer.hpp"
#include "../../core/Device.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "resource/MeshletTypes.hpp"
#include "resource/Types.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <chrono>
#include <utility>

namespace render::mesh
{
    MeshStreamManager::MeshStreamManager(core::Device& device,
                                         gpudriven::MergedMeshBuffer& mergedBuffer)
        : device(device)
          , mergedBuffer(mergedBuffer)
    {
    }

    MeshStreamManager::~MeshStreamManager()
    {
        std::lock_guard<std::mutex> lock(pendingReadsMutex);
        for (auto& future : pendingReads)
        {
            if (future.valid())
            {
                future.wait();
            }
        }
    }

    void MeshStreamManager::requestMesh(const std::string& meshPath)
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);

        auto it = meshStates.find(meshPath);
        if (it != meshStates.end())
        {
            it->second.referenceCount++;
            return;
        }

        MeshStreamingState state;
        state.referenceCount = 1;
        state.headerParsed = false;
        state.generation = nextGeneration++;
        meshStates[meshPath] = std::move(state);
    }

    bool MeshStreamManager::registerInMemoryMesh(const InMemoryMeshData& mesh)
    {
        if (mesh.meshKey.empty() || mesh.submeshes.empty())
            return false;

        {
            std::lock_guard<std::mutex> lock(meshStatesMutex);
            auto existing = meshStates.find(mesh.meshKey);
            if (existing != meshStates.end())
            {
                // Already registered (or, pathologically, a file-backed mesh is using this key).
                // Either way there is nothing to upload.
                return existing->second.inMemory;
            }
        }

        // reserveMesh reads exactly three things off the header - numSubmeshes, each submesh name,
        // and each LOD's vertex/index COUNT - so everything file-related is left at its default.
        resource::MeshStreamHeader header;
        header.numSubmeshes = static_cast<uint32_t>(mesh.submeshes.size());
        header.submeshes.resize(mesh.submeshes.size());

        for (size_t subIdx = 0; subIdx < mesh.submeshes.size(); ++subIdx)
        {
            const auto& src = mesh.submeshes[subIdx];
            auto& dst = header.submeshes[subIdx];
            dst.name = src.name;
            for (uint32_t lod = 0; lod < gpudriven::LOD_LEVEL_COUNT; ++lod)
            {
                dst.lods[lod].vertexCount = src.lods[lod].vertexCount;
                dst.lods[lod].indexCount = src.lods[lod].indexCount;
            }
        }

        auto* meshInfo = mergedBuffer.reserveMesh(mesh.meshKey, header);
        if (!meshInfo)
        {
            vfLogError("MeshStreamManager: Failed to reserve space for in-memory mesh {}", mesh.meshKey);
            return false;
        }

        for (uint32_t subIdx = 0; subIdx < header.numSubmeshes; ++subIdx)
        {
            const auto& src = mesh.submeshes[subIdx];
            for (uint32_t lod = 0; lod < gpudriven::LOD_LEVEL_COUNT; ++lod)
            {
                const auto& lodData = src.lods[lod];
                if (lodData.vertexCount == 0 || lodData.indexCount == 0)
                    continue;

                gpudriven::LODUploadData upload;
                upload.vertexData = lodData.vertices;
                upload.vertexCount = lodData.vertexCount;
                upload.indexData = lodData.indices;
                upload.indexCount = lodData.indexCount;

                if (!mergedBuffer.uploadLOD(mesh.meshKey, src.name, subIdx, lod, upload))
                {
                    vfLogError("MeshStreamManager: in-memory upload failed for {}:{} LOD{}",
                               mesh.meshKey, src.name, lod);
                    mergedBuffer.freeMesh(mesh.meshKey);
                    return false;
                }

                // Without this the LOD stays in Uploading and is never considered renderable.
                mergedBuffer.markLODReady(mesh.meshKey, src.name, subIdx, lod);
            }
        }

        {
            std::lock_guard<std::mutex> lock(meshStatesMutex);
            MeshStreamingState state;
            state.referenceCount = 1;
            state.headerParsed = true; // keeps update() from ever calling openMeshStream on it
            state.inMemory = true;
            state.generation = nextGeneration++;
            meshStates[mesh.meshKey] = std::move(state);
        }

        // NOTE: meshlets are deliberately not registered. HLOD proxies fall back to the
        // non-mesh-shader draw path, the same fallback openMeshStream already logs when
        // MeshletBuffer::reserveMeshlets fails.
        vfLogInfo("MeshStreamManager: registered in-memory mesh '{}' ({} submeshes)",
                  mesh.meshKey, header.numSubmeshes);
        return true;
    }

    void MeshStreamManager::releaseInMemoryMesh(const std::string& meshKey)
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);

        auto it = meshStates.find(meshKey);
        if (it == meshStates.end() || !it->second.inMemory)
            return;

        if (meshletBuffer)
            meshletBuffer->freeAllMeshlets(meshKey);
        mergedBuffer.freeMesh(meshKey);
        meshStates.erase(it);

        vfLogInfo("MeshStreamManager: released in-memory mesh '{}'", meshKey);
    }

    bool MeshStreamManager::isInMemoryMesh(const std::string& meshKey) const
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);
        auto it = meshStates.find(meshKey);
        return it != meshStates.end() && it->second.inMemory;
    }

    void MeshStreamManager::unrequestMesh(const std::string& meshPath)
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);

        auto it = meshStates.find(meshPath);
        if (it == meshStates.end())
        {
            return;
        }

        // VK-1594: an in-memory mesh has no backing file, so the force-release below would drop
        // geometry nothing can ever restore. Only releaseInMemoryMesh may free it.
        if (it->second.inMemory)
        {
            return;
        }

        // Force-release: requestMesh is called per-frame so ref count is not a
        // traditional acquire/release counter. Free GPU resources immediately.
        if (meshletBuffer)
        {
            meshletBuffer->freeAllMeshlets(meshPath);
        }
        mergedBuffer.freeMesh(meshPath);

        meshStates.erase(it); // the next update drops the requests that still hold the file

        vfLogInfo("MeshStreamManager::unrequestMesh: Released '{}'", meshPath);
    }

    void MeshStreamManager::openRequestedMeshes()
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);
        size_t openFiles = static_cast<size_t>(std::ranges::count_if(meshStates, [](const auto& entry)
        {
            return !entry.second.file.expired();
        }));

        for (auto& [path, state] : meshStates)
        {
            if (openFiles >= maxOpenFiles)
                break; // every open file has a request or a read, so another update comes to the rest
            if (state.headerParsed || state.referenceCount == 0)
                continue;
            if (state.updatesUntilRetry > 0)
            {
                --state.updatesUntilRetry;
                continue;
            }

            openMeshStream(path, state);
            if (!state.file.expired())
                ++openFiles;
        }
    }

    void MeshStreamManager::openMeshStream(const std::string& meshPath, MeshStreamingState& state)
    {
        const std::shared_ptr<resource::MeshStreamHandle> file = resource::MeshStreamResource::openStream(meshPath);
        if (!file)
        {
            vfLogError("MeshStreamManager: Failed to open stream for {}", meshPath);
            state.updatesUntilRetry = openRetryUpdates;
            return;
        }

        const auto& header = file->getHeader();
        auto* meshInfo = mergedBuffer.reserveMesh(meshPath, header);
        if (!meshInfo)
        {
            vfLogError("MeshStreamManager: Failed to reserve space for {}", meshPath);
            state.updatesUntilRetry = openRetryUpdates;
            return;
        }

        if (meshletBuffer && file->hasMeshletData())
        {
            auto* meshletAlloc = meshletBuffer->reserveMeshlets(meshPath, header);
            if (meshletAlloc)
            {
                for (uint32_t subIdx = 0; subIdx < header.numSubmeshes; ++subIdx)
                {
                    const auto& submeshInfo = header.submeshes[subIdx];
                    auto* loc = mergedBuffer.getSubmeshLocationMutable(meshPath, submeshInfo.name, subIdx);
                    if (loc)
                    {
                        const auto* alloc = meshletBuffer->getAllocation(meshPath, submeshInfo.name, subIdx);
                        if (alloc)
                        {
                            for (uint32_t lod = 0; lod < gpudriven::LOD_LEVEL_COUNT; ++lod)
                            {
                                loc->meshletLods[lod] = meshletBuffer->getMeshletLODInfo(*alloc, lod);
                            }
                        }
                    }
                }
            }
            else if (std::ranges::any_of(header.submeshes, &resource::SubmeshStreamInfo::hasMeshletData))
            {
                // The GPU-driven renderer draws nothing of a mesh without its meshlets, so all of it waits.
                vfLogError("MeshStreamManager: Failed to reserve meshlet space for {}", meshPath);
                mergedBuffer.freeMesh(meshPath);
                state.updatesUntilRetry = openRetryUpdates;
                return;
            }
        }

        state.headerParsed = true;
        state.file = file;
        scheduleInitialLODs(meshPath, state.generation, file);
    }

    void MeshStreamManager::scheduleInitialLODs(const std::string& meshPath, uint64_t generation,
                                                const std::shared_ptr<resource::MeshStreamHandle>& file)
    {
        const auto& header = file->getHeader();
        for (uint32_t subIdx = 0; subIdx < header.numSubmeshes; ++subIdx)
        {
            const auto& submesh = header.submeshes[subIdx];

            StreamingRequest request;
            request.meshPath = meshPath;
            request.submeshName = submesh.name;
            request.submeshIndex = subIdx;
            request.lodLevel = COARSEST_LOD;
            request.generation = generation;
            request.file = file;
            streamingQueue.push_back(std::move(request));

            auto* loc = mergedBuffer.getSubmeshLocationMutable(meshPath, submesh.name, subIdx);
            if (loc)
            {
                loc->lodStates[COARSEST_LOD] = gpudriven::LODStreamState::Queued;
            }
        }
    }

    void MeshStreamManager::update()
    {
        bytesStreamedThisFrame = 0;

        openRequestedMeshes();

        processPendingReads();

        processPendingUploads();

        dropReleasedRequests();

        processStreamingQueue();
    }

    void MeshStreamManager::processStreamingQueue()
    {
        std::lock_guard<std::mutex> lock(pendingReadsMutex);
        
        while (pendingReads.size() < maxPendingReads &&
            !streamingQueue.empty() &&
            bytesStreamedThisFrame < maxBytesPerFrame)
        {
            const auto next = std::ranges::min_element(streamingQueue,
                [](const StreamingRequest& a, const StreamingRequest& b) { return a.isReadBefore(b); });
            StreamingRequest request = std::move(*next);
            *next = std::move(streamingQueue.back());
            streamingQueue.pop_back();

            auto* loc = mergedBuffer.getSubmeshLocationMutable(request.meshPath, request.submeshName,
                                                               request.submeshIndex);
            if (!loc) continue;

            auto currentState = loc->lodStates[request.lodLevel];
            if (currentState != gpudriven::LODStreamState::Queued)
            {
                continue;
            }

            loc->lodStates[request.lodLevel] = gpudriven::LODStreamState::Streaming;
            pendingReads.push_back(asyncReadLOD(std::move(request), meshletBuffer != nullptr));
        }
    }

    bool MeshStreamManager::isCurrentRead(const StreamingResult& result) const
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);
        auto it = meshStates.find(result.meshPath);
        return it != meshStates.end() && it->second.generation == result.generation;
    }

    void MeshStreamManager::handleCompletedRead(const StreamingResult& result)
    {
        gpudriven::LODUploadData uploadData{
            result.vertices.data(),
            static_cast<uint32_t>(result.vertices.size()),
            result.indices.data(),
            static_cast<uint32_t>(result.indices.size())
        };
        bool uploaded = mergedBuffer.uploadLOD(
            result.meshPath,
            result.submeshName,
            result.submeshIndex,
            result.lodLevel,
            uploadData
        );

        if (!uploaded) return;

        if (meshletBuffer && result.meshlets.hasMeshletData())
        {
            std::lock_guard<std::mutex> lock(meshStatesMutex);
            const auto* loc = mergedBuffer.getSubmeshLocation(
                result.meshPath, result.submeshName, result.submeshIndex);
            if (loc)
            {
                const auto& lodInfo = loc->lods[result.lodLevel];
                if (lodInfo.vertexCount > 0 && loc->meshletLods[result.lodLevel].meshletCount > 0)
                {
                    meshletBuffer->uploadMeshletData(
                        result.meshPath,
                        result.submeshName,
                        result.submeshIndex,
                        result.lodLevel,
                        result.meshlets,
                        lodInfo.vertexOffset
                    );
                }
            }
        }

        PendingUpload pending;
        pending.meshPath = result.meshPath;
        pending.submeshName = result.submeshName;
        pending.submeshIndex = result.submeshIndex;
        pending.lodLevel = result.lodLevel;
        pendingUploads.push_back(pending);

        size_t bytes = result.vertices.size() * sizeof(resource::Vertex) +
            result.indices.size() * sizeof(uint32_t);
        bytesStreamedThisFrame += bytes;
    }

    void MeshStreamManager::queueHigherQualityLODs(const StreamingResult& result)
    {
        auto* loc = mergedBuffer.getSubmeshLocationMutable(
            result.meshPath, result.submeshName, result.submeshIndex);
        if (!loc) return;

        for (uint32_t lod = 0; lod < COARSEST_LOD; ++lod)
        {
            if (loc->lodStates[lod] == gpudriven::LODStreamState::NotRequested)
            {
                StreamingRequest request;
                request.meshPath = result.meshPath;
                request.submeshName = result.submeshName;
                request.submeshIndex = result.submeshIndex;
                request.lodLevel = lod;
                request.generation = result.generation;
                request.file = result.file;
                streamingQueue.push_back(std::move(request));

                loc->lodStates[lod] = gpudriven::LODStreamState::Queued;
            }
        }
    }

    void MeshStreamManager::processPendingReads()
    {
        std::lock_guard<std::mutex> lock(pendingReadsMutex);

        for (auto it = pendingReads.begin(); it != pendingReads.end();)
        {
            if (it->wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
            {
                StreamingResult result = it->get();

                if (!isCurrentRead(result))
                {
                    // VK-1867: the mesh was released meanwhile; a newer request reads the file again.
                }
                else
                {
                    if (result.success)
                        handleCompletedRead(result);
                    else
                        vfLogError("MeshStreamManager: Failed to read LOD {} for {}:{}",
                                   result.lodLevel, result.meshPath, result.submeshName);

                    // Also after a failure: a finer LOD may still be good, and without one the mesh is invisible.
                    if (result.lodLevel == COARSEST_LOD)
                        queueHigherQualityLODs(result);
                }

                it = pendingReads.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void MeshStreamManager::processPendingUploads()
    {
        for (const auto& pending : pendingUploads)
        {
            mergedBuffer.markLODReady(pending.meshPath, pending.submeshName, pending.submeshIndex, pending.lodLevel);
        }
        pendingUploads.clear();
    }

    void MeshStreamManager::dropReleasedRequests()
    {
        std::lock_guard<std::mutex> lock(meshStatesMutex);
        std::erase_if(streamingQueue, [this](const StreamingRequest& request)
        {
            const auto it = meshStates.find(request.meshPath);
            return it == meshStates.end() || it->second.generation != request.generation;
        });
    }

    // VK-1903: through the open file, never by path. A reimport may replace the file at any moment, and the offsets of
    // the old header mean nothing in the new file; the handle keeps reading the old one.
    std::future<StreamingResult> MeshStreamManager::asyncReadLOD(StreamingRequest request, bool withMeshlets)
    {
        return std::async(std::launch::async, [request = std::move(request), withMeshlets]() mutable
        {
            StreamingResult result;
            result.file = std::move(request.file); // the lambda lives until the future is gone and must not own it
            result.generation = request.generation;
            result.meshPath = std::move(request.meshPath);
            result.submeshName = std::move(request.submeshName);
            result.submeshIndex = request.submeshIndex;
            result.lodLevel = request.lodLevel;

            result.success = result.file->readLODLevel(result.submeshIndex, result.lodLevel,
                                                       result.vertices, result.indices);
            if (result.success && withMeshlets && result.file->hasMeshletData() &&
                !result.file->readMeshletData(result.submeshIndex, result.meshlets))
            {
                result.meshlets = {}; // it may hold a part of them
            }
            return result;
        });
    }
}
