#pragma once

#include <array>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <future>
#include <mutex>
#include <glm/glm.hpp>
#include "../gpudriven/GPUDrivenTypes.hpp"
#include "resource/MeshletTypes.hpp"

namespace core
{
    class Device;
}

namespace resource
{
    class MeshStreamHandle;
    struct MeshStreamHeader;
}

namespace render::gpudriven
{
    class MergedMeshBuffer;
    class MeshletBuffer;
}

namespace render::mesh
{
    constexpr uint32_t COARSEST_LOD = gpudriven::LOD_LEVEL_COUNT - 1;

    struct StreamingRequest
    {
        std::string meshPath;
        std::string submeshName;
        uint32_t submeshIndex = 0;
        uint32_t lodLevel = 0;
        uint64_t generation = 0; // the MeshStreamingState it was queued for
        // VK-1934: the queued requests and the running reads own the file, so it closes after the last read of the
        // mesh. exFAT and some network drives cannot replace an open file, and the C runtime opens 512 at most.
        std::shared_ptr<resource::MeshStreamHandle> file;

        // The coarsest LOD makes a mesh visible, so those of all meshes come first. Then one mesh after the other:
        // that closes files, and the meshes behind maxOpenFiles can be opened.
        bool isReadBefore(const StreamingRequest& other) const
        {
            const bool coarsest = lodLevel == COARSEST_LOD;
            if (coarsest != (other.lodLevel == COARSEST_LOD))
                return coarsest;
            if (generation != other.generation)
                return generation < other.generation;
            return lodLevel < other.lodLevel;
        }
    };

    struct StreamingResult
    {
        std::string meshPath;
        std::string submeshName;
        uint32_t submeshIndex = 0;
        uint32_t lodLevel = 0;
        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        resource::SubmeshMeshletData meshlets; // empty when the file has none, or no mesh shader needs them
        bool success = false;
        uint64_t generation = 0; // the MeshStreamingState this read was started for
        std::shared_ptr<resource::MeshStreamHandle> file; // handed on to the requests for the finer LODs
    };

    struct MeshStreamingState
    {
        std::weak_ptr<resource::MeshStreamHandle> file; // only to count open files: StreamingRequest::file owns it
        uint32_t referenceCount = 0;
        bool headerParsed = false;
        uint32_t updatesUntilRetry = 0; // after the file could not be opened, or there was no room for the mesh

        // VK-1867: unique per state. A read still running when its mesh is released must not land in the state
        // a new request creates for the same path: after a reimport it holds the old file's geometry.
        uint64_t generation = 0;

        // VK-1594: geometry that was pushed in from memory rather than streamed from a file.
        // There is no file to re-stream from, so unrequestMesh must not evict it - only an
        // explicit releaseInMemoryMesh may.
        bool inMemory = false;
    };

    // VK-1594: non-owning view of one LOD of an in-memory mesh. Valid only for the duration of
    // the registerInMemoryMesh call - the buffer is copied straight to the GPU.
    struct InMemoryLODData
    {
        const resource::Vertex* vertices = nullptr;
        uint32_t vertexCount = 0;
        const uint32_t* indices = nullptr;  // indices are LOD-local, not global
        uint32_t indexCount = 0;
    };

    struct InMemorySubmeshData
    {
        std::string name;
        std::array<InMemoryLODData, gpudriven::LOD_LEVEL_COUNT> lods;
        const resource::SubmeshMeshletData* meshlets = nullptr; // of all LODs; nothing is drawn without them
    };

    struct InMemoryMeshData
    {
        std::string meshKey;
        std::vector<InMemorySubmeshData> submeshes;
    };

    class MeshStreamManager
    {
    private:
        core::Device& device;
        gpudriven::MergedMeshBuffer& mergedBuffer;
        gpudriven::MeshletBuffer* meshletBuffer = nullptr; 

        std::unordered_map<std::string, MeshStreamingState> meshStates;
        mutable std::mutex meshStatesMutex;
        uint64_t nextGeneration = 1; // guarded by meshStatesMutex

        std::vector<StreamingRequest> streamingQueue;

        std::vector<std::future<StreamingResult>> pendingReads;
        mutable std::mutex pendingReadsMutex;

        struct PendingUpload
        {
            std::string meshPath;
            std::string submeshName;
            uint32_t submeshIndex;
            uint32_t lodLevel;
        };

        std::vector<PendingUpload> pendingUploads;

        size_t maxBytesPerFrame = 4 * 1024 * 1024; // 4MB per frame
        uint32_t maxPendingReads = 4;
        static constexpr size_t maxOpenFiles = 128; // the whole process has 512
        static constexpr uint32_t openRetryUpdates = 60;

        size_t bytesStreamedThisFrame = 0;

    public:
        explicit MeshStreamManager(core::Device& device,
                                   gpudriven::MergedMeshBuffer& mergedBuffer);
        ~MeshStreamManager();
        MeshStreamManager(const MeshStreamManager&) = delete;
        MeshStreamManager& operator=(const MeshStreamManager&) = delete;

        void requestMesh(const std::string& meshPath);

        void unrequestMesh(const std::string& meshPath);

        // VK-1594: register geometry the caller already holds in RAM (baked HLOD proxies) under a
        // synthetic key, so it draws through the normal MeshComponent -> MergedMeshBuffer path.
        //
        // The state is created with headerParsed = true and no file, which is what makes this
        // work without touching the rest of the pipeline: update() only calls openMeshStream for
        // entries whose header is unparsed, and GPUDrivenRenderer::updateMeshStreaming's
        // unconditional per-frame requestMesh simply bumps the refcount on the existing entry.
        //
        // Idempotent: re-registering an already-registered key is a no-op returning true.
        // False when there is no room for the vertices, the indices or the meshlets; nothing is left behind then.
        bool registerInMemoryMesh(const InMemoryMeshData& mesh);

        // Releases geometry registered by registerInMemoryMesh. Nothing will re-stream it.
        void releaseInMemoryMesh(const std::string& meshKey);

        [[nodiscard]] bool isInMemoryMesh(const std::string& meshKey) const;

        void update();

        void setMeshletBuffer(gpudriven::MeshletBuffer* buffer) { meshletBuffer = buffer; }

    private:
        void openRequestedMeshes();
        void openMeshStream(const std::string& meshPath, MeshStreamingState& state);
        void storeMeshletRanges(const std::string& meshPath, const resource::MeshStreamHeader& header);
        void scheduleInitialLODs(const std::string& meshPath, uint64_t generation,
                                 const std::shared_ptr<resource::MeshStreamHandle>& file);
        void processStreamingQueue();
        void processPendingReads();
        void processPendingUploads();
        void dropReleasedRequests();

        [[nodiscard]] bool isCurrentRead(const StreamingResult& result) const;
        void handleCompletedRead(const StreamingResult& result);
        void queueHigherQualityLODs(const StreamingResult& result);

        static std::future<StreamingResult> asyncReadLOD(StreamingRequest request, bool withMeshlets);
    };
}
