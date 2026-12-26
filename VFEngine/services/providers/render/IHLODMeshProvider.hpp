#pragma once
#include <string>

// VK-1594: taken by const reference only; the adapter includes the definition.
namespace world { struct HLODFileData; }

namespace services
{
    class IHLODMeshProvider
    {
    public:
        virtual ~IHLODMeshProvider() = default;

        // VK-1594: upload a baked HLOD proxy's geometry under a synthetic mesh key so it draws
        // through the ordinary MeshComponent path. Returns false if the GPU-driven renderer is
        // not available, in which case the proxy simply stays invisible.
        virtual bool registerHLODMesh(const std::string& meshKey, const ::world::HLODFileData& data) = 0;
        virtual void releaseHLODMesh(const std::string& meshKey) = 0;
    };
}
